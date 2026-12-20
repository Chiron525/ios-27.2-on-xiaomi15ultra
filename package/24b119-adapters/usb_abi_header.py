# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Render the reviewed 24B119 Apple USB controller class declarations."""

import argparse
import json
from pathlib import Path

from legacy_display_header import discriminator, require

PREFIX = {
    14: 'void free()',
    21: 'bool init(OSDictionary *properties = nullptr)',
    44: 'IOReturn setProperties(OSObject *)',
    77: 'bool didTerminate(IOService *, IOOptionBits, bool *)',
    79: 'void systemWillShutdown(IOOptionBits)',
    84: 'void registerService(IOOptionBits options = 0)',
    86: 'bool start(IOService *)',
    87: 'void stop(IOService *)',
    88: 'bool open(IOService *, IOOptionBits options = 0, void *arg = nullptr)',
    89: 'void close(IOService *, IOOptionBits options = 0)',
    91: 'bool handleOpen(IOService *, IOOptionBits, void *)',
    92: 'void handleClose(IOService *, IOOptionBits)',
    93: 'bool handleIsOpen(const IOService *) const',
    94: 'bool terminate(IOOptionBits options = 0)',
    101: 'bool matchPropertyTable(OSDictionary *, SInt32 *)',
    108: 'bool attach(IOService *)',
    111: 'IOWorkLoop *getWorkLoop() const',
    117: 'IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *)',
    132: 'IOReturn message(UInt32, IOService *, void *arg = nullptr)',
    145: 'void PMstop()',
    155: 'IOReturn setPowerState(unsigned long, IOService *)',
    156: 'unsigned long maxCapabilityForDomainState(IOPMPowerFlags)',
    157: 'unsigned long initialPowerStateForDomainState(IOPMPowerFlags)',
    159: 'IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *)',
    160: 'IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *)',
}


def write_usb_header(abi, output):
    parent = abi['class']
    size = abi['instance_size']
    lines = ['// Generated from the reviewed 24B119 Apple USB ABI fixture.',
             '#pragma once', '#include <IOKit/IOService.h>', '']
    for slot, alias in abi['aliases'].items():
        lines.append(f'#define {alias} {abi["methods"][slot]["name"]}')
    for constant, offset in abi.get('members', {}).items():
        lines.append(f'inline constexpr unsigned {constant} = {offset};')
    lines += ['', f'class {parent} : public IOService {{',
              f'    OSDeclareAbstractStructors({parent})',
              f'    unsigned char originalPrivate[{size} - sizeof(IOService)];', 'public:']
    lines += [f'    {PREFIX[slot]} override;' for slot in abi['prefix_overrides']]
    for slot, method in abi['methods'].items():
        name = method['name']
        mangled = f'_ZN{len(parent)}{parent}{len(name)}{name}E{method["mangled_parameters"]}'
        require(discriminator(mangled) == int(abi['slots'][int(slot)][1], 16),
                f'{parent} slot {slot} PAC diversity')
        suffix = ' = 0' if int(slot) in abi['pure_slots'] else ''
        lines.append(f'    virtual {method["returns"]} {name}({method["parameters"]}){suffix};')
    lines += ['};', f'static_assert(sizeof({parent}) == {size}, "24B119 instance size");', '']
    output.write_text('\n'.join(lines))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    write_usb_header(json.loads(args.fixture.read_text()), args.output)
