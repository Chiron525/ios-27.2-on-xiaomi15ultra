// SPDX-License-Identifier: BSD-2-Clause
// Included by coachz_baseband.cpp. XNU's raw-IP KPI joins the board's IPA backend.
// CommCenter owns WDS and address configuration; this layer never dials or invents addresses.
#include <sys/socket.h>
#include <sys/sockio.h>
#if __has_include(<sys/sockio_private.h>)
#include <sys/sockio_private.h>
#endif
#include <sys/kpi_mbuf.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
extern "C" {
#include <net/bpf.h>
}
#include <netinet/in.h>
extern "C" {
#include <netinet/ip.h>
#include <netinet/ip_var.h>
#include <netinet/udp.h>
#include <netinet/udp_var.h>
extern struct ipstat ipstat;
extern struct udpstat udpstat;
}

extern "C" int coachz_modem_data_send(uint32_t, const uint8_t *, uint32_t);
extern "C" void coachz_modem_data_receiver(void (*)(uint32_t, const uint8_t *, uint32_t, uint32_t));

namespace {
struct bb_pdp_if {
  ifnet_t ifp;
  mbuf_t head, tail;
  uint32_t queued, families, blocked;
  uint8_t congested;
  uint64_t tx, rx, dropped, busy, requested;
};
static bb_pdp_if bb_pdp_ifaces[CBP_INTERFACES];
static IOLock *bb_pdp_lock;
static uint32_t bb_pdp_initialized;
static constexpr int BB_PDP_MIN_MTU = 1280;
static constexpr int BB_PDP_MAX_MTU = 1492;

#if CBD_SM8750_DATA
static uint32_t pdp1_tx_logged, pdp1_rx_logged, pdp1_icmp_logged;

[[clang::noinline]] static void bb_pdp_log_ims_packet(bool tx, const uint8_t *ip, uint32_t n)
{
  const uint32_t ver = ip[0] >> 4;
  const uint32_t proto = ver == 6 && n >= 40u ? ip[6] : (ver == 4 && n >= 20u ? ip[9] : 0);
  const bool icmp = proto == 58u;
  auto *count = icmp ? &pdp1_icmp_logged : tx ? &pdp1_tx_logged : &pdp1_rx_logged;
  auto logged = __atomic_load_n(count, __ATOMIC_RELAXED);
  do {
    if (logged >= (icmp ? 2u : 10u)) return;
  } while (!__atomic_compare_exchange_n(count, &logged, logged + 1u, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED));

  const uint32_t off = ver == 6 ? 40u : (ip[0] & 0x0fu) * 4u;
  uint32_t sport = 0, dport = 0;
  // An IPv4 non-initial fragment has no transport header. Reject invalid IHLs too.
  if ((proto == 6 || proto == 17) && off + 4u <= n &&
      (ver == 6 || (off >= 20u && !(ip[6] & 0x1fu) && !ip[7]))) {
    sport = (uint32_t(ip[off]) << 8) | ip[off + 1u];
    dport = (uint32_t(ip[off + 2u]) << 8) | ip[off + 3u];
  }
  kprintf("XGPU XBB IMSPKT %s len=%u v=%u nh=%u p=%u->%u\n", tx ? "tx" : "rx", n, ver, proto, sport, dport);
}
#endif

struct bb_pdp_unsupported_ioctls {
  uint32_t calls, used;
  uint32_t commands[BB_PDP_UNSUPPORTED_IOCTL_SLOTS];
};
static bb_pdp_unsupported_ioctls bb_pdp_ioctl_stats;

static void bb_pdp_note_unsupported_ioctl(uint32_t cmd)
{
  IOLockLock(bb_pdp_lock);
  auto &stats = bb_pdp_ioctl_stats;
  if (stats.calls != UINT32_MAX) stats.calls++;
  if (stats.used < BB_PDP_UNSUPPORTED_IOCTL_SLOTS) {
    unsigned i = 0;
    while (i < stats.used && stats.commands[i] != cmd) i++;
    if (i == stats.used) stats.commands[stats.used++] = cmd;
  }
  IOLockUnlock(bb_pdp_lock);
}

#if CBD_SM8750_DATA
static void bb_fmt_pdp_ioctls(char (&out)[BB_PDP_IOCTL_LOG_CAPACITY])
{
  out[0] = '\0';
  if (!__atomic_load_n(&bb_pdp_initialized, __ATOMIC_ACQUIRE)) return;
  IOLockLock(bb_pdp_lock);
  const auto stats = bb_pdp_ioctl_stats;
  IOLockUnlock(bb_pdp_lock);
  if (!stats.calls) return;

  size_t used = snprintf(out, sizeof out, " uioctl=%u[", stats.calls);
  for (unsigned i = 0; i < stats.used; i++) {
    used += snprintf(out + used, sizeof out - used, "%s%x", i ? "," : "", stats.commands[i]);
  }
  out[used++] = ']';
  out[used] = '\0';
}
#endif

static errno_t bb_pdp_demux(ifnet_t, mbuf_t m, char *, protocol_family_t *family)
{
  uint8_t first;
  if (mbuf_copydata(m, 0, 1, &first)) return ENOENT;
  *family = first >> 4 == 4 ? PF_INET : first >> 4 == 6 ? PF_INET6 : 0;
  return *family ? 0 : EPROTONOSUPPORT;
}
static errno_t bb_pdp_add_proto(ifnet_t, protocol_family_t f, const ifnet_demux_desc *, uint32_t)
{ return f == PF_INET || f == PF_INET6 ? 0 : EPROTONOSUPPORT; }
static errno_t bb_pdp_del_proto(ifnet_t ifp, protocol_family_t family)
{
  printf("COACHZ pdp: unplumb unit %u family %u\n", ifnet_unit(ifp), family);
  return 0;
}
static errno_t bb_pdp_input(ifnet_t ifp, protocol_family_t f, mbuf_t m, char *)
{
  if (proto_input(f, m)) { mbuf_freem(m); ifnet_stat_increment_in(ifp, 0, 0, 1); }
  return 0;
}
static errno_t bb_pdp_pre_output(ifnet_t, protocol_family_t, mbuf_t *, const sockaddr *, void *, char *, char *)
{ return 0; }  // raw IP: no link header, software checksums, no advertised offloads
// in_domifattach/proto_plumb is used again after CommCenter tears an IP service down.
// Match XNU's utun_attach_proto contract, including EEXIST for an attached protocol.
static errno_t bb_pdp_plumb(ifnet_t ifp, protocol_family_t family)
{
  ifnet_attach_proto_param proto = {};
  proto.input = bb_pdp_input; proto.pre_output = bb_pdp_pre_output;
  const errno_t error = ifnet_attach_protocol(ifp, family, &proto);
  printf("COACHZ pdp: plumb unit %u family %u result %d\n", ifnet_unit(ifp), family, error);
  return error;
}
static errno_t bb_pdp_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
  auto *ifr = static_cast<ifreq *>(data);
  switch (cmd) {
    case SIOCGIFDEVMTU:
      if (!ifr) return EINVAL;
      ifr->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);
      ifr->ifr_devmtu.ifdm_min = BB_PDP_MIN_MTU;
      ifr->ifr_devmtu.ifdm_max = BB_PDP_MAX_MTU;
      return 0;
    case SIOCSIFMTU:
      if (!ifr || ifr->ifr_mtu < BB_PDP_MIN_MTU || ifr->ifr_mtu > BB_PDP_MAX_MTU) return EINVAL;
      return ifnet_set_mtu(ifp, static_cast<uint32_t>(ifr->ifr_mtu));
    case SIOCSIFADDR:
      // Activate the raw-IP interface when XNU applies CommCenter's first address.
      if (CBD_SM8750_DATA) return ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
      return 0;
    case SIOCSIFFLAGS: case SIOCSIFDSTADDR:
    case SIOCADDMULTI: case SIOCDELMULTI:
      return 0;
#ifdef SIOCSIFCONGESTEDLINK
    case SIOCSIFCONGESTEDLINK:
      if (ifr) {
        auto *p = static_cast<bb_pdp_if *>(ifnet_softc(ifp));
        __atomic_store_n(&p->congested, ifr->ifr_intval != 0, __ATOMIC_RELAXED);
      }
      return 0;
#endif
#ifdef SIOCGIFCONGESTEDLINK
    case SIOCGIFCONGESTEDLINK: {
      if (!ifr) return EINVAL;
      auto *p = static_cast<bb_pdp_if *>(ifnet_softc(ifp));
      ifr->ifr_intval = __atomic_load_n(&p->congested, __ATOMIC_RELAXED);
      return 0;
    }
#endif
    default:
      bb_pdp_note_unsupported_ioctl(static_cast<uint32_t>(cmd));
      return EOPNOTSUPP;
  }
}
static errno_t bb_pdp_output(ifnet_t ifp, mbuf_t m)
{
  auto *p = static_cast<bb_pdp_if *>(ifnet_softc(ifp));
  __atomic_fetch_add(&p->requested, 1u, __ATOMIC_RELAXED);
  const size_t len = mbuf_pkthdr_len(m);
  uint8_t first = 0;
  if (!len || len > ifnet_mtu(ifp) || mbuf_copydata(m, 0, 1, &first)) { mbuf_freem(m); return EMSGSIZE; }
  const uint32_t bit = cbp_family_bit(first >> 4);
  IOLockLock(bb_pdp_lock);
  if (!bit || !(p->families & bit) || p->blocked || p->queued == 64u) {
    p->dropped++; IOLockUnlock(bb_pdp_lock); mbuf_freem(m); return ENETDOWN;
  }
  mbuf_setnextpkt(m, nullptr);
  if (p->tail) mbuf_setnextpkt(p->tail, m); else p->head = m;
  p->tail = m; p->queued++;
  IOLockUnlock(bb_pdp_lock);
  return 0;
}
static void bb_pdp_receive(uint32_t mux, const uint8_t *ip, uint32_t n, uint32_t version)
{
  if (!bb_pdp_lock || !cbp_mux_ok(mux) || !n || (version != 4 && version != 6)) return;
#if CBD_SM8750_DATA
  if (mux == 2u) bb_pdp_log_ims_packet(false, ip, n);
#endif
  auto *p = &bb_pdp_ifaces[mux - 1u];
  IOLockLock(bb_pdp_lock);
  const bool usable = p->ifp && (p->families & cbp_family_bit(version)) && !p->blocked;
  if (!usable) p->dropped++;
  IOLockUnlock(bb_pdp_lock);
  if (!usable || !(ifnet_flags(p->ifp) & IFF_UP)) return;
  mbuf_t m = nullptr;
  if (mbuf_allocpacket(MBUF_DONTWAIT, n, nullptr, &m) || !m) return;
  if (mbuf_copyback(m, 0, n, ip, MBUF_DONTWAIT)) { mbuf_freem(m); return; }
  mbuf_pkthdr_setrcvif(m, p->ifp);
  mbuf_pkthdr_setheader(m, nullptr);
  bpf_tap_in(p->ifp, DLT_RAW, m, nullptr, 0);
  ifnet_stat_increment_param inc = {};
  inc.packets_in = 1; inc.bytes_in = n;
  // ifnet_input consumes the packet on both success and error.
  if (ifnet_input(p->ifp, m, &inc)) p->dropped++;
  else p->rx++;
}
static void bb_pdp_init()
{
  if (__atomic_load_n(&bb_pdp_initialized, __ATOMIC_ACQUIRE)) return;
  bb_pdp_lock = IOLockAlloc();
  if (!bb_pdp_lock) return;
  const errno_t ipv4 = proto_register_plumber(PF_INET, IFNET_FAMILY_CELLULAR, bb_pdp_plumb, nullptr);
  const errno_t ipv6 = proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, bb_pdp_plumb, nullptr);
  printf("COACHZ pdp: protocol plumbers IPv4 %d IPv6 %d\n", ipv4, ipv6);
  for (uint32_t i = 0; i < CBP_INTERFACES; i++) {
    auto *p = &bb_pdp_ifaces[i];
    ifnet_init_eparams init = {};
    init.ver = IFNET_INIT_CURRENT_VERSION; init.len = sizeof init;
    init.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    init.name = "pdp_ip"; init.unit = i;
    init.family = IFNET_FAMILY_CELLULAR; init.type = IFT_CELLULAR; init.softc = p;
    init.output = bb_pdp_output; init.demux = bb_pdp_demux;
    init.add_proto = bb_pdp_add_proto; init.del_proto = bb_pdp_del_proto; init.ioctl = bb_pdp_ioctl;
    errno_t error = ifnet_allocate_extended(&init, &p->ifp);
    if (!error) {
      ifnet_set_hdrlen(p->ifp, 0); ifnet_set_addrlen(p->ifp, 0);
      ifnet_set_mtu(p->ifp, BB_PDP_MAX_MTU);  // Allow headroom for the largest supported MAP header.
      ifnet_set_flags(p->ifp, IFF_POINTOPOINT | IFF_MULTICAST | IFF_NOARP, 0xffff);
      ifnet_set_eflags(p->ifp, IFEF_NOAUTOIPV6LL, IFEF_NOAUTOIPV6LL);
      error = ifnet_attach(p->ifp, nullptr);
      if (error) { ifnet_release(p->ifp); p->ifp = nullptr; }
      else __atomic_fetch_add(&bb_pdp_count, 1u, __ATOMIC_RELEASE);
    }
    if (!error) {
      error = bb_pdp_plumb(p->ifp, PF_INET);
      if (!error || error == EEXIST) error = bb_pdp_plumb(p->ifp, PF_INET6);
      if (!error || error == EEXIST) error = bpf_attach(p->ifp, DLT_RAW, 0, nullptr, nullptr);
    }
    printf("COACHZ pdp: pdp_ip%u mux %u registered result %d (initially down)\n", i, i + 1u, error);
  }
  coachz_modem_data_receiver(bb_pdp_receive);
  __atomic_store_n(&bb_pdp_initialized, 1u, __ATOMIC_RELEASE);
}

// QRTR owner only. Release bb_lock before calling the network stack or ringing GSI.
static void bb_pdp_poll()
{
  if (!__atomic_load_n(&bb_pdp_initialized, __ATOMIC_ACQUIRE)) return;
  uint32_t active[CBP_INTERFACES] = {};
  IOLockLock(bb_lock);
  const bool mav25 = bb_qmux.mav25;
  if (bb_data_ready()) bb_pdp_active(active);
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < CBP_INTERFACES; i++) {
    auto *p = &bb_pdp_ifaces[i];
    if (!p->ifp) continue;
    IOLockLock(bb_pdp_lock);
    const bool changed = p->families != active[i];
    p->families = active[i];
    IOLockUnlock(bb_pdp_lock);
    if (changed) {
      ifnet_set_flags(p->ifp, active[i] ? IFF_RUNNING : 0, IFF_RUNNING);
      printf("COACHZ pdp: pdp_ip%u active families %u\n", i, active[i]);
#if CBD_SM8750_DATA
      kprintf("XGPU XBB PDP pdp_ip%u fam=%u\n", i, active[i]);
#endif
    }
    for (unsigned batch = 0; batch < 16; batch++) {
      IOLockLock(bb_pdp_lock);
      mbuf_t m = p->head;
      if (m) { p->head = mbuf_nextpkt(m); if (!p->head) p->tail = nullptr; p->queued--; mbuf_setnextpkt(m, nullptr); }
      const bool usable = p->families && !p->blocked;
      IOLockUnlock(bb_pdp_lock);
      if (!m) break;
      uint8_t ip[BB_PDP_MAX_MTU];
      const uint32_t n = static_cast<uint32_t>(mbuf_pkthdr_len(m));
      int error = ENETDOWN;
      if (usable && (ifnet_flags(p->ifp) & IFF_UP) && !mbuf_copydata(m, 0, n, ip) &&
          (active[i] & cbp_family_bit(ip[0] >> 4))) {
        uint8_t dad_target[16];
        if (mav25 && (active[i] & cbp_family_bit(6)) && cbp_parse_ipv6_dad_ns(ip, n, dad_target)) {
          bb_pdp_notify_ipv6_dad(i + 1u, dad_target);
          error = 0;
        } else error = coachz_modem_data_send(i + 1u, ip, n);
      }
      if (error == EBUSY || error == EAGAIN || error == ENOBUFS) {
        IOLockLock(bb_pdp_lock);
        if (p->queued >= 64u) { p->dropped++; IOLockUnlock(bb_pdp_lock); mbuf_freem(m); break; }
        mbuf_setnextpkt(m, p->head); p->head = m; if (!p->tail) p->tail = m; p->queued++; p->busy++;
        IOLockUnlock(bb_pdp_lock);
        break;
      }
      if (!error) {
#if CBD_SM8750_DATA
        if (i == 1u) bb_pdp_log_ims_packet(true, ip, n);
#endif
        bpf_tap_out(p->ifp, DLT_RAW, m, nullptr, 0);
        p->tx++;
        ifnet_stat_increment_out(p->ifp, 1, n, 0);
      } else { p->dropped++; ifnet_stat_increment_out(p->ifp, 0, 0, 1); }
      mbuf_freem(m);
    }
  }
}
static IOReturn bb_pdp_block(uint32_t unit, uint32_t blocked)
{
  if (unit >= CBP_INTERFACES || !bb_pdp_lock) return kIOReturnBadArgument;
  IOLockLock(bb_pdp_lock); bb_pdp_ifaces[unit].blocked = !!blocked; IOLockUnlock(bb_pdp_lock);
  return kIOReturnSuccess;
}
static void bb_pdp_report(unsigned second)
{
  if (!bb_pdp_lock) return;
  IOLockLock(bb_pdp_lock);
  for (uint32_t i = 0; i < CBP_INTERFACES; i++) {
    const auto &p = bb_pdp_ifaces[i];
    printf("COACHZ pdp: %u s unit %u families %u blocked %u queued %u tx %llu rx %llu drop %llu busy %llu\n",
      second, i, p.families, p.blocked, p.queued, p.tx, p.rx, p.dropped, p.busy);
    if (p.ifp && (p.requested || p.rx)) printf("COACHZ pdp stack: %u s unit %u requested %llu flags 0x%x mtu %u\n",
      second, i, p.requested, ifnet_flags(p.ifp), ifnet_mtu(p.ifp));
  }
  IOLockUnlock(bb_pdp_lock);
  printf("COACHZ pdp IP: %u s in %u delivered %u checksum %u short %u badlen %u noroute %u UDP in %u out %u checksum %u noport %u full %u\n",
    second, ipstat.ips_total, ipstat.ips_delivered, ipstat.ips_badsum, ipstat.ips_tooshort, ipstat.ips_badlen, ipstat.ips_noroute,
    udpstat.udps_ipackets, udpstat.udps_opackets, udpstat.udps_badsum, udpstat.udps_noport, udpstat.udps_fullsock);
}
}
