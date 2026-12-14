/* Step-18 test SSDT (QEMU -acpitable): a static laptop battery, AC adapter and lid, and a _CST with an I/O C2 for CPU 0. */
DefinitionBlock ("", "SSDT", 2, "OCARIN", "POWERTST", 1)
{
    External (\_SB.CPUS.C000, DeviceObj)

    Scope (\_SB.CPUS.C000)
    {
        /* C1 halts; C2 reads P_LVL2 of the q35 PM block (PMBASE 0x600 + 0x14), the classic ACPI I/O C-state. */
        Method (_CST, 0, NotSerialized)
        {
            Return (Package () {
                2,
                Package () { ResourceTemplate () { Register (FFixedHW, 0, 0, 0) }, 1, 1, 1000 },
                Package () { ResourceTemplate () { Register (SystemIO, 8, 0, 0x614) }, 2, 50, 500 }
            })
        }
    }

    Scope (\_SB)
    {
        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, 1)
            Method (_STA, 0, NotSerialized) { Return (0x1F) }
            /* Revision 1, mWh units, 50000 design, 48000 last full, rechargeable, 11.4 V, warning 5000, low 2000, 37 cycles. */
            Method (_BIX, 0, NotSerialized)
            {
                Return (Package () {
                    1, 0, 50000, 48000, 1, 11400, 5000, 2000, 37, 50000, 1000, 1000, 1000, 1000, 100, 100,
                    "OCARINA-TEST", "0001", "LION", "OcarinaOs", 1
                })
            }
            /* Discharging at 10 W with 36000 mWh left: 75 % of the last full charge. */
            Method (_BST, 0, NotSerialized) { Return (Package () { 1, 10000, 36000, 11800 }) }
            Method (_BTP, 1, NotSerialized) { }
        }

        Device (AC)
        {
            Name (_HID, "ACPI0003")
            Method (_PSR, 0, NotSerialized) { Return (0) }
        }

        Device (GFX0)
        {
            Name (_ADR, 0x00020000)
            Name (BRIT, 60)
            Method (_BCL, 0, NotSerialized) { Return (Package () { 80, 40, 20, 40, 60, 80, 100 }) }
            Method (_BCM, 1, NotSerialized) { Store (Arg0, BRIT) }
            Method (_BQC, 0, NotSerialized) { Return (BRIT) }
        }

        Device (LID0)
        {
            Name (_HID, EisaId ("PNP0C0D"))
            Method (_LID, 0, NotSerialized) { Return (1) }
        }
    }
}
