// SPDX-License-Identifier: BSD-2-Clause-Patent

extern "C" void xuanyuan_modem_start(void);

static void xuanyuanBasebandStart()
{
    auto *baseband = IORegistryEntry::fromPath("/baseband", gIODTPlane);
    if (!baseband) return;
    const auto *compatible = OSDynamicCast(OSData, baseband->getProperty("compatible"));
    static constexpr char mav25[] = "baseband,mav25";
    bool enabled = false;
    if (compatible) {
        const auto *names = static_cast<const char *>(compatible->getBytesNoCopy());
        size_t remaining = compatible->getLength();
        while (remaining) {
            const auto *end = static_cast<const char *>(memchr(names, 0, remaining));
            if (!end) break;
            const size_t length = end - names + 1;
            if (length == sizeof(mav25) && !memcmp(names, mav25, length)) {
                enabled = true;
                break;
            }
            names += length;
            remaining -= length;
        }
    }
    baseband->release();
    if (enabled) xuanyuan_modem_start();
}
