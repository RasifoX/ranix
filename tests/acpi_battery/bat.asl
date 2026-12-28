/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A battery, and three devices that try what osl.c refuses, for test_acpi_battery.c:
 * iasl -p bat bat.asl; qemu ... -acpitable file=bat.aml; ranix.acpi_battery=1 */
DefinitionBlock ("", "SSDT", 2, "RANIX", "BATTEST", 1)
{
    External (\_SB, DeviceObj)
    Scope (\_SB)
    {
        OperationRegion (RGN, SystemMemory, 0xFED00000, 0x400)          // the HPET, which has a value
        Field (RGN, DWordAcc, Lock, Preserve) { CAPS, 32, PERD, 32 }
        OperationRegion (LOWM, SystemMemory, 0x00200000, 0x10)   // kernel RAM: must be refused
        Field (LOWM, DWordAcc, NoLock, Preserve) { LOW0, 32 }
        OperationRegion (SMI, SystemIO, 0xB2, 1)                 // must be refused
        Field (SMI, ByteAcc, NoLock, Preserve) { SMIC, 8 }
        Device (BAT1)
        {
            Name (_HID, 0x0A0CD041)
            Name (LEFT, 3000)
            Method (_STA) { Return (0x1F) }
            Method (_BIX) { Return (Package () { 1, 1, 6000, 5000, 1, 11550, 500, 200, 7, 80000, 1, 1, 1, 1, 10, 10, "P", "1", "LION", "RANIX", 0 }) }
            Method (_BST) {
                If (LNotEqual (PERD, Zero)) { Subtract (LEFT, 10, LEFT) }
                Return (Package () { 1, 1500, LEFT, 11800 }) }
        }
        Device (BAT2)      // its method writes kernel RAM: no numbers may come out
        {
            Name (_HID, 0x0A0CD041)
            Method (_BIF) { Return (Package () { 0, 50000, 48000, 1, 11550, 500, 200, 1, 1, "a", "b", "c", "d" }) }
            Method (_BST) { Store (0x41414141, LOW0) Return (Package () { 2, 9000, 24000, 12000 }) }
        }
        Device (ACAD)
        {
            Name (_HID, "ACPI0003")
            Method (_PSR) { Return (One) }
        }
        Device (AC2)
        {
            Name (_HID, "ACPI0003")
            Method (_PSR) { Store (0x55, SMIC) Return (One) }
        }
    }
}
