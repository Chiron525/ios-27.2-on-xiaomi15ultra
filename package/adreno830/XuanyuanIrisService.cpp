/* Lazy IOKit service and diagnostics for SM8750 Iris decode. */
#include "XuanyuanIrisPrivate.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>

extern "C" void xuanyuanIrisServiceInit() __asm__("__GLOBAL__sub_I_XuanyuanIrisService.cpp");
extern "C" kmod_info_t g_kernel_kmod_info;

iris_controller g_iris;

namespace {
IOLock *iris_lock;
uint32_t next_client_session_id;

class IrisGuard {
public:
    IrisGuard() { IOLockLock(iris_lock); }
    ~IrisGuard() { IOLockUnlock(iris_lock); }
};

uint32_t iris_active_count()
{
    uint32_t active = 0;
    for (const auto &session : g_iris.sessions) active += session.active;
    return active;
}

uint32_t iris_session_dma_live()
{
    uint32_t live = iris_dma_pool_live_count();
    for (const auto &session : g_iris.sessions) {
        live += (session.bitstream.kva != 0) + (session.intern_slab.kva != 0) +
            (session.intern_bin.kva != 0) + (session.intern_comv.kva != 0) +
            (session.intern_non_comv.kva != 0) + (session.intern_line.kva != 0) +
            (session.intern_persist.kva != 0) + (session.intern_dpb.kva != 0);
        for (const auto &raw : session.raw) live += raw.kva != 0;
    }
    return live;
}

bool iris_sync_activity()
{
    uint64_t pixels_per_second = 0;
    uint32_t active = 0;
    bool high_bandwidth = false;
    for (const auto &session : g_iris.sessions) {
        if (!session.active) continue;
        ++active;
        pixels_per_second += iris_session_eff_px_per_sec(session.width, session.height,
            session.fps, session.is_10bit);
        high_bandwidth |= iris_dec_post_psc_needs_high_bw(session.width, session.height, session.is_10bit);
    }
    if (!active) {
        if (g_iris.dma_shutdown_unconfirmed) return false;
        iris_dma_pool_purge_all();
        if (iris_dma_pool_live_count() && !iris_hw_recover_vpu()) return false;
    }
    g_iris.target_mc0_bw_kbps = high_bandwidth ? (uint32_t)IRIS_BCM_MC0_BW_HIGH_KBPS :
        iris_aggregate_mc0_bw_kbps(pixels_per_second, active);
    return iris_hw_set_rpmh_active(active != 0);
}

bool iris_pid_alive(int pid)
{
    proc_t proc = proc_find(pid);
    if (!proc) return false;
    proc_rele(proc);
    return true;
}

int iris_close(iris_session &session)
{
    int err = EIO;
    for (uint32_t i = 0; i < IRIS_SESSION_CLOSE_MAX_RETRIES && g_iris.hw_ready; ++i) {
        err = iris_hfi_session_close(&session);
        if (!err) break;
    }
    if (!err) {
        ++g_iris.dec_sessions_closed;
        bzero(&session, sizeof(session));
        return 0;
    }
    // A missing CLOSE acknowledgement can leave firmware referencing this session's DMA.
    g_iris.hw_ready = false;
    ++g_iris.fault_count;
    session.error = err;
    (void)iris_hw_recover_vpu();
    return err;
}

void iris_reap()
{
    for (auto &session : g_iris.sessions) {
        if (!session.active || iris_pid_alive(session.owner_pid)) continue;
        const int pid = session.owner_pid;
        iris_dma_set_owner_pid(0);
        (void)iris_close(session);
        iris_dma_pool_purge_pid(pid);
    }
    for (const auto &entry : g_iris.dma_pool) {
        if (entry.in_use && !iris_pid_alive(entry.owner_pid)) iris_dma_pool_purge_pid(entry.owner_pid);
    }
}

void iris_get_info(XuanyuanIrisDeviceInfo &info)
{
    info.version = XUANYUAN_IRIS_ABI_VERSION;
    info.flags = IRIS_INFO_DEV_PRESENT | IRIS_INFO_DECODER | IRIS_INFO_HEVC_MAIN10;
    info.max_width = IRIS_MAX_WIDTH;
    info.max_height = IRIS_MAX_HEIGHT;
    if (iris_hw_probe_firmware()) {
        info.flags |= IRIS_INFO_FW_PRESENT;
        info.fw_size = g_iris.fw_size;
        info.codecs_mask = IRIS_CODEC_MASK_H264 | IRIS_CODEC_MASK_HEVC;
    }
    if (g_iris.hw_ready) info.flags |= IRIS_INFO_HW_READY;
}

int iris_open(XuanyuanIrisSessionParams &params, const void *client, int pid)
{
    if (params.domain != IRIS_DOMAIN_DECODER || params.session_id || params.fps > 240u ||
        params.reserved0[0] || params.reserved0[1] || params.reserved0[2] || params.reserved1 ||
        params.width < IRIS_DEC_MIN_DIM || params.width > IRIS_MAX_WIDTH ||
        params.height < IRIS_DEC_MIN_DIM || params.height > IRIS_MAX_HEIGHT ||
        ((params.width | params.height) & 1u)) return EINVAL;
    const bool is_hevc = params.codec_type == IRIS_CODEC_HEVC;
    if ((!is_hevc && params.codec_type != IRIS_CODEC_H264) ||
        params.profile > (is_hevc ? IRIS_HEVC_PROFILE_MAIN10 : 0u) ||
        (!is_hevc && (params.color_full_range & IRIS_COLOR_FLAG_10BIT_P010))) return EOPNOTSUPP;

    iris_reap();
    iris_dma_set_owner_pid(pid);
    if (!iris_hw_ensure_ready()) {
        (void)iris_sync_activity();
        return ENODEV;
    }
    if (next_client_session_id == UINT32_MAX) return ENOSPC;

    for (unsigned i = 0; i < IRIS_MAX_SESSIONS; ++i) {
        auto &session = g_iris.sessions[i];
        if (session.active) continue;
        bzero(&session, sizeof(session));
        session.active = true;
        session.owner_client = client;
        session.owner_pid = pid;
        session.session_id = i + 1u;  // Stable IOVA slot.
        session.client_session_id = ++next_client_session_id;
        session.width = params.width;
        session.height = params.height;
        session.codec_type = params.codec_type;
        session.fps = params.fps;
        session.is_10bit = is_hevc && ((params.color_full_range & IRIS_COLOR_FLAG_10BIT_P010) ||
            params.profile == IRIS_HEVC_PROFILE_MAIN10);
        session.dec_prealloc_hint = iris_dec_should_prealloc_open(session.codec_type,
            session.is_10bit, session.fps);
        const int error = iris_sync_activity() ? iris_hfi_session_open(&session) : EIO;
        if (error) {
            (void)iris_close(session);
            (void)iris_sync_activity();
            return error;
        }
        ++g_iris.dec_sessions_opened;
        params.session_id = session.client_session_id;
        return 0;
    }
    return EBUSY;
}

IOReturn iris_result(int error)
{
    switch (error) {
    case 0: return kIOReturnSuccess;
    case EINVAL: case EFAULT: return kIOReturnBadArgument;
    case ENODEV: return kIOReturnNoDevice;
    case ENXIO: return kIOReturnNotFound;
    case EOPNOTSUPP: return kIOReturnUnsupported;
    case ETIMEDOUT: return kIOReturnTimeout;
    case EBUSY: return kIOReturnBusy;
    case ENOMEM: return kIOReturnNoMemory;
    case ENOSPC: return kIOReturnNoSpace;
    case EAGAIN: return kIOReturnNotReady;
    default: return kIOReturnIOError;
    }
}

int iris_diag(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    char line[512];
    {
        IrisGuard guard;
        snprintf(line, sizeof(line),
            "fw_present=%u fw_size=%u hw_ready=%u active=%u dma_live=%u dma_pool=%u "
            "dec_frames=%llu dec_h264=%llu dec_hevc=%llu dec_10bit=%llu faults=%u "
            "timeouts=%u recoveries=%u rpmh_active=%u smmu_cb=%d"
            " last_in_tag=%llu last_out_tag=%llu closed=%u",
            unsigned(g_iris.fw_present), g_iris.fw_size, unsigned(g_iris.hw_ready),
            iris_active_count(), iris_session_dma_live(), g_iris.dma_pool_count,
            (unsigned long long)g_iris.dec_frames_total, (unsigned long long)g_iris.dec_h264_total,
            (unsigned long long)g_iris.dec_hevc_total, (unsigned long long)g_iris.p010_dec_frames_total,
            g_iris.fault_count, g_iris.timeout_count, g_iris.recovery_count,
            unsigned(g_iris.rpmh_active), g_iris.smmu_owned ? int(g_iris.smmu_cb) : -1,
            (unsigned long long)g_iris.last_in_tag, (unsigned long long)g_iris.last_out_tag,
            g_iris.dec_sessions_closed);
    }
    return sysctl_handle_string(oid, line, sizeof(line), req);
}
} // namespace

SYSCTL_DECL(_kern);
#if XNU_KERNEL_PRIVATE
SYSCTL_NODE_MANUAL(_kern, OID_AUTO, xuanyuan, CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, "Xuanyuan");
SYSCTL_OID_MANUAL(_kern_xuanyuan, OID_AUTO, iris_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    nullptr, 0, iris_diag, "A", "Xuanyuan Iris decode diagnostics");
#else
SYSCTL_NODE(_kern, OID_AUTO, xuanyuan, CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, "Xuanyuan");
SYSCTL_PROC(_kern_xuanyuan, OID_AUTO, iris_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    nullptr, 0, iris_diag, "A", "Xuanyuan Iris decode diagnostics");
#endif

class XuanyuanIrisService : public IOService {
    OSDeclareDefaultStructors(XuanyuanIrisService)
public:
    bool start(IOService *provider) override
    {
        return IOService::start(provider) &&
            setProperty("NativeSandboxGrantProcess", "*") &&
            setProperty("IOUserClientClass", "XuanyuanIrisUserClient");
    }
};
OSDefineMetaClassAndStructors(XuanyuanIrisService, IOService)

class XuanyuanIrisUserClient : public IOUserClient {
    OSDeclareDefaultStructors(XuanyuanIrisUserClient)
    task_t owner_task_ = nullptr;
    int owner_pid_ = 0;
    bool closed_ = false;

    iris_session *find(uint32_t id)
    {
        if (!id) return nullptr;
        for (auto &session : g_iris.sessions) {
            if (session.active && session.client_session_id == id &&
                session.owner_pid == owner_pid_ && session.owner_client == this) return &session;
        }
        return nullptr;
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *props) override
    {
        if (type || !task || !IOUserClient::initWithTask(task, security, type, props)) return false;
        owner_task_ = task;
        owner_pid_ = proc_pid(current_proc());
        return owner_pid_ > 0;
    }

    bool start(IOService *provider) override
    {
        return OSDynamicCast(XuanyuanIrisService, provider) && IOUserClient::start(provider);
    }

    IOReturn clientClose() override
    {
        {
            IrisGuard guard;
            if (closed_) return kIOReturnSuccess;
            closed_ = true;
            iris_dma_set_owner_pid(0);
            for (auto &session : g_iris.sessions) {
                if (!session.active || session.owner_client != this) continue;
                (void)iris_close(session);
                // Recovery can retain the DMA until PAS confirms the halt.
                session.owner_client = nullptr;
            }
            iris_dma_pool_purge_pid(owner_pid_);
            (void)iris_sync_activity();
        }
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientDied() override { return clientClose(); }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        if (current_task() != owner_task_ || proc_pid(current_proc()) != owner_pid_) return kIOReturnNotPermitted;
        if (!args || args->scalarInputCount || args->scalarOutputCount ||
            args->structureInputDescriptor || args->structureOutputDescriptor) return kIOReturnBadArgument;
        size_t input_size = 0, output_size = 0;
        switch (selector) {
        case XuanyuanIrisMethodGetInfo: output_size = sizeof(XuanyuanIrisDeviceInfo); break;
        case XuanyuanIrisMethodOpenSession: input_size = output_size = sizeof(XuanyuanIrisSessionParams); break;
        case XuanyuanIrisMethodDecodeFrame: input_size = output_size = sizeof(XuanyuanIrisDecodeFrame); break;
        case XuanyuanIrisMethodCloseSession: case XuanyuanIrisMethodFlushSession: input_size = sizeof(uint32_t); break;
        default: return kIOReturnUnsupported;
        }
        if (args->structureInputSize != input_size || args->structureOutputSize != output_size ||
            (input_size && !args->structureInput) || (output_size && !args->structureOutput))
            return kIOReturnBadArgument;

        IrisGuard guard;
        if (closed_) return kIOReturnNotOpen;
        iris_dma_set_owner_pid(owner_pid_);
        int error = 0;
        switch (selector) {
        case XuanyuanIrisMethodGetInfo: {
            XuanyuanIrisDeviceInfo info{};
            iris_get_info(info);
            memcpy(args->structureOutput, &info, sizeof(info));
            break;
        }
        case XuanyuanIrisMethodOpenSession: {
            XuanyuanIrisSessionParams params;
            memcpy(&params, args->structureInput, sizeof(params));
            error = iris_open(params, this, owner_pid_);
            if (!error) memcpy(args->structureOutput, &params, sizeof(params));
            break;
        }
        case XuanyuanIrisMethodDecodeFrame: {
            XuanyuanIrisDecodeFrame frame;
            memcpy(&frame, args->structureInput, sizeof(frame));
            auto *session = find(frame.session_id);
            if (!session) return kIOReturnNotFound;
            error = iris_hfi_session_decode(session, &frame);
            if (!error) memcpy(args->structureOutput, &frame, sizeof(frame));
            break;
        }
        default: {
            uint32_t id;
            memcpy(&id, args->structureInput, sizeof(id));
            auto *session = find(id);
            if (!session) return kIOReturnNotFound;
            if (selector == XuanyuanIrisMethodFlushSession) {
                error = iris_hfi_session_flush(session);
            } else {
                error = iris_close(*session);
                if (!iris_sync_activity() && !error) error = EIO;
            }
            break;
        }
        }
        if (error) g_iris.last_error = error;
        args->structureOutputSize = error ? 0 : (uint32_t)output_size;
        return iris_result(error);
    }
};
OSDefineMetaClassAndStructors(XuanyuanIrisUserClient, IOUserClient)

extern "C" void xuanyuan_iris_service_start(void)
{
    static bool metaInitialized = false;
    if (iris_lock) return;
    if (!metaInitialized) {
        void *mod = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!mod) {
            kprintf("XGPU XIRIS preModLoad failed\n");
            kprintf("XGPU XIRIS service published=0\n");
            return;
        }
        xuanyuanIrisServiceInit();
        if (OSMetaClass::postModLoad(mod) != kOSReturnSuccess) {
            kprintf("XGPU XIRIS postModLoad failed\n");
            kprintf("XGPU XIRIS service published=0\n");
            return;
        }
        metaInitialized = true;
    }

    IOService *provider = IOService::getResourceService();
    if (!provider) provider = IOService::getPlatform();
    auto *service = OSTypeAlloc(XuanyuanIrisService);
    if (!service) {
        kprintf("XGPU XIRIS service published=0\n");
        return;
    }
    if (provider && service->init() && service->attach(provider)) {
        iris_lock = IOLockAlloc();
        if (iris_lock && service->start(provider)) {
#if XNU_KERNEL_PRIVATE
            sysctl_register_oid(&sysctl__kern_xuanyuan);
            sysctl_register_oid(&sysctl__kern_xuanyuan_iris_diag);
#endif
            service->registerService();
            kprintf("XGPU XIRIS service published=1\n");
            service->release();
            return;
        }
        if (iris_lock) IOLockFree(iris_lock);
        iris_lock = nullptr;
        service->detach(provider);
    }
    kprintf("XGPU XIRIS service published=0\n");
    service->release();
}
