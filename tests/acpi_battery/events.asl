/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A controller with a power button and a lid, for tests/ecevents.py. The script plays
 * it: its ports are registers of serial ports that nobody uses. */
DefinitionBlock ("", "SSDT", 2, "RANIX", "EVTEST", 1)
{
    Scope (\_SB)
    {
        Device (EC0)
        {
            Name (_HID, EisaId ("PNP0C09"))
            Name (_CRS, ResourceTemplate () { IO (Decode16, 0x03EF, 0x03EF, 0, 1) IO (Decode16, 0x02FF, 0x02FF, 0, 1) })
            Name (OPEN, One)
            Method (_Q33) { Sleep (20) Notify (PWRB, 0x80) }
            Method (_Q0D) { Store (LNot (OPEN), OPEN) Notify (\_SB.LID0, 0x80) }
            Method (_Q24) { Sleep (1) }
        }
        Device (PWRB) { Name (_HID, EisaId ("PNP0C0C")) }
        Device (LID0) { Name (_HID, EisaId ("PNP0C0D")) Method (_LID) { Return (^^EC0.OPEN) } }
    }
}
