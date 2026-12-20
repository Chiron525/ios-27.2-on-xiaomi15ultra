// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOHIDDevice declarations for the pinned 24A446 driver ABI.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>

enum IOHIDReportType : unsigned { kIOHIDReportTypeInput = 0 };
class IOHIDDevice : public IOService {
    OSDeclareAbstractStructors(IOHIDDevice)
    unsigned char originalPrivate[0xd0 - sizeof(IOService)];
public:
    using IOService::setProperty;
    IOReturn Dispatch(IORPC) override;
    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    bool setProperty(const OSSymbol *, OSObject *) override;
    bool willTerminate(IOService *, IOOptionBits) override;
    bool didTerminate(IOService *, IOOptionBits, bool *) override;
    IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;
    IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool handleOpen(IOService *, IOOptionBits, void *) override;
    void handleClose(IOService *, IOOptionBits) override;
    bool handleIsOpen(const IOService *) const override;
    bool matchPropertyTable(OSDictionary *, SInt32 *) override;
    IOReturn message(UInt32, IOService *, void *) override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque168_249901();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque169_215519();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque170_21284();
    virtual OSString *newTransportString() const;
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque172_59639();
    virtual OSString *newProductString() const;
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque174_273923();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque175_29500();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque176_208047();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque177_144950();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque178_92990();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque179_72668();
    virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const = 0;
    virtual IOReturn handleReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits);
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque182_91688();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque183_6340();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque184_46388();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque185_129441();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque186_35375();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque187_231702();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque188_140906();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque189_191791();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque190_61156();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque191_63506();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque192_3968();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque193_22722();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque194_103640();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque195_51007();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque196_39960();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque197_2042();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque198_47148();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque199_71411();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque200_44659();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque201_26510();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque202_30100();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque203_7985();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque204_53319();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque205_79226();
    virtual __attribute__((deprecated("Opaque ABI slot"))) void opaque206_9504();
};
static_assert(sizeof(IOHIDDevice)==0xd0, "IOHIDDevice instance extent");
