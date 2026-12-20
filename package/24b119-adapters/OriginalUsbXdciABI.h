// Generated from the reviewed 24B119 Apple USB ABI fixture.
#pragma once
#include <IOKit/IOService.h>

#define XDCI_KEEP_CONFIGURATIONS opaque179_10982
#define XDCI_DESIRED_POWER opaque227_13068
#define XDCI_TRANSPORT_ACTIVE opaque267_28401
#define XDCI_POWER_ON opaque268_23051
#define XDCI_POWER_OFF opaque269_7179
#define XDCI_PARAMETERS opaque270_40245
#define XDCI_CONTROLLER_RESET opaque275_42938
#define XDCI_PERIODIC_CAPACITY opaque276_64527
#define XDCI_PERIODIC_USAGE opaque277_270732
#define XDCI_PERIODIC_SET opaque278_49071
inline constexpr unsigned kXdciMap = 0x448;
inline constexpr unsigned kXdciRegisters = 0x450;
inline constexpr unsigned kXdciPeriodicUsage = 0x58c;
inline constexpr unsigned kXdciParameters = 0x2628;

class AppleUSBXDCI : public IOService {
    OSDeclareAbstractStructors(AppleUSBXDCI)
    unsigned char originalPrivate[0x2650 - sizeof(IOService)];
public:
    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    IOReturn setProperties(OSObject *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool terminate(IOOptionBits options = 0) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    IOReturn setPowerState(unsigned long, IOService *) override;
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
    IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) override;
    virtual void opaque168_80514();
    virtual void opaque169_12247();
    virtual void opaque170_59161();
    virtual void opaque171_41939();
    virtual void opaque172_172822();
    virtual void opaque173_66378();
    virtual void opaque174_28409();
    virtual void opaque175_179075();
    virtual void opaque176_158017();
    virtual void opaque177_61756();
    virtual void opaque178_41119();
    virtual bool opaque179_10982() = 0;
    virtual void opaque180_21911();
    virtual void opaque181_7772();
    virtual void opaque182_3436();
    virtual void opaque183_48692();
    virtual void opaque184_353640();
    virtual void opaque185_66400();
    virtual void opaque186_252017();
    virtual void opaque187_134321();
    virtual void opaque188_8911();
    virtual void opaque189_65152();
    virtual void opaque190_16725();
    virtual void opaque191_63362();
    virtual void opaque192_7721();
    virtual void opaque193_95960();
    virtual void opaque194_198711();
    virtual void opaque195_33516();
    virtual void opaque196_60629();
    virtual void opaque197_11209();
    virtual void opaque198_195820();
    virtual void opaque199_3291();
    virtual void opaque200_62531();
    virtual void opaque201_11();
    virtual void opaque202_5609();
    virtual void opaque203_37109();
    virtual void opaque204_46767();
    virtual void opaque205_42862();
    virtual void opaque206_45454();
    virtual void opaque207_100187();
    virtual void opaque208_122303();
    virtual void opaque209_89734();
    virtual void opaque210_74184();
    virtual void opaque211_87658();
    virtual void opaque212_134975();
    virtual void opaque213_117855();
    virtual void opaque214_30558();
    virtual void opaque215_34770();
    virtual void opaque216_208310();
    virtual void opaque217_24828();
    virtual void opaque218_70899();
    virtual void opaque219_34733();
    virtual void opaque220_101929();
    virtual void opaque221_82633();
    virtual void opaque222_12012();
    virtual void opaque223_42682();
    virtual void opaque224_147450();
    virtual void opaque225_111328();
    virtual void opaque226_239472();
    virtual uint32_t opaque227_13068();
    virtual void opaque228_5718();
    virtual void opaque229_24137();
    virtual void opaque230_25687();
    virtual void opaque231_120202();
    virtual void opaque232_36440();
    virtual void opaque233_167871();
    virtual void opaque234_34984();
    virtual void opaque235_13622();
    virtual void opaque236_64291();
    virtual void opaque237_16243();
    virtual void opaque238_36201();
    virtual void opaque239_105965();
    virtual void opaque240_32648();
    virtual void opaque241_69298();
    virtual void opaque242_22580();
    virtual void opaque243_98223();
    virtual void opaque244_55128();
    virtual void opaque245_69411();
    virtual void opaque246_215256();
    virtual void opaque247_42811();
    virtual void opaque248_63742();
    virtual void opaque249_41213();
    virtual void opaque250_74631();
    virtual void opaque251_82165();
    virtual void opaque252_188902();
    virtual void opaque253_24899();
    virtual void opaque254_208848();
    virtual void opaque255_47426();
    virtual void opaque256_408();
    virtual void opaque257_47919();
    virtual void opaque258_59322();
    virtual void opaque259_22350();
    virtual void opaque260_7958();
    virtual void opaque261_51111();
    virtual void opaque262_15999();
    virtual void opaque263_31724();
    virtual void opaque264_149256();
    virtual void opaque265_73469();
    virtual void opaque266_2669();
    virtual bool opaque267_28401() = 0;
    virtual IOReturn opaque268_23051() = 0;
    virtual IOReturn opaque269_7179() = 0;
    virtual void opaque270_40245() = 0;
    virtual void opaque271_24159();
    virtual void opaque272_95478();
    virtual void opaque273_28581();
    virtual void opaque274_119971();
    virtual IOReturn opaque275_42938();
    virtual uint32_t opaque276_64527();
    virtual uint32_t opaque277_270732() = 0;
    virtual void opaque278_49071(uint32_t) = 0;
    virtual void opaque279_86946();
};
static_assert(sizeof(AppleUSBXDCI) == 0x2650, "24B119 instance size");
