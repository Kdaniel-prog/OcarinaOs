/* tools/test/acpi/acpi_test_tables.asl — QEMU q35 test SSDTs, one per -D THERMAL, CPPC or CRITICAL (see docs/testing.md, "ACPI test tables"). */
DefinitionBlock ("", "SSDT", 2, "OCARIN", "GAP4TEST", 1)
{
    External (\_SB.CPUS.C000, DeviceObj)
    External (\_SB.CPUS.C001, DeviceObj)
    External (\_SB.CPUS.C002, DeviceObj)
    External (\_SB.CPUS.C003, DeviceObj)

#ifdef THERMAL
    Scope (\_SB)
    {
        Name (PSSP, Package () {
            Package () { 3200, 35000, 10, 10, 0x20, 0x20 },
            Package () { 2400, 25000, 10, 10, 0x18, 0x18 },
            Package () { 1600, 15000, 10, 10, 0x10, 0x10 },
            Package () { 800, 8000, 10, 10, 0x08, 0x08 }
        })
        Method (PCTP) {
            Return (Package () {
                ResourceTemplate () { Register (SystemIO, 8, 0, 0x80, 1) },
                ResourceTemplate () { Register (SystemIO, 8, 0, 0x80, 1) }
            })
        }
    }
    Scope (\_SB.CPUS.C000) { Method (_PSS) { Return (\_SB.PSSP) } Method (_PCT) { Return (\_SB.PCTP ()) } Name (_PPC, 0) }
    Scope (\_SB.CPUS.C001) { Method (_PSS) { Return (\_SB.PSSP) } Method (_PCT) { Return (\_SB.PCTP ()) } Name (_PPC, 0) }
    Scope (\_SB.CPUS.C002) { Method (_PSS) { Return (\_SB.PSSP) } Method (_PCT) { Return (\_SB.PCTP ()) } Name (_PPC, 0) }
    Scope (\_SB.CPUS.C003) { Method (_PSS) { Return (\_SB.PSSP) } Method (_PCT) { Return (\_SB.PCTP ()) } Name (_PPC, 0) }

    Scope (\_TZ)
    {
        Name (TVAL, 3332)                      // 60.0 C, above the fan trip
        Name (FANS, 0)
        Device (FAN0)
        {
            Name (_HID, EisaId ("PNP0C0B"))
            Name (_UID, 0)
            Method (_PS0) { FANS = 1  TVAL = 3132  Notify (\_TZ.TZ00, 0x80) }   // the fan cools the zone to 40.0 C
            Method (_PS3) { FANS = 0 }
        }
        ThermalZone (TZ00)
        {
            Method (_TMP) { Return (TVAL) }
            Method (_CRT) { Return (3782) }    // 105.0 C
            Method (_AC0) { Return (3232) }    // 50.0 C
            Name (_AL0, Package () { \_TZ.FAN0 })
        }
        ThermalZone (TZ01)
        {
            Method (_TMP) { Return (3682) }    // 95.0 C, above the passive trip for good
            Method (_CRT) { Return (3782) }
            Method (_PSV) { Return (3632) }    // 90.0 C
            Name (_PSL, Package () { \_SB.CPUS.C001 })
            Name (_TC1, 2)
            Name (_TC2, 5)
            Name (_TSP, 10)                    // sample every second while cooling
        }
    }
#endif

#ifdef CPPC
    Scope (\_SB)
    {
        Method (CPCP) {
            Return (Package () {
                23, 3,
                32, 24, 8, 8,                                                       // highest, nominal, lowest non-linear, lowest
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // guaranteed: not supported
                ResourceTemplate () { Register (SystemIO, 8, 0, 0x80, 1) },         // desired performance
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // minimum
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // maximum
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // performance reduction tolerance
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // time window
                0,                                                                  // counter wraparound time
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // reference counter
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // delivered counter
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // performance limited
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // enable
                0,                                                                  // autonomous selection
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // autonomous activity window
                ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },        // energy performance preference
                24,                                                                 // reference performance
                800, 2400                                                           // lowest and nominal frequency (MHz)
            })
        }
    }
    Scope (\_SB.CPUS.C000) { Method (_CPC) { Return (\_SB.CPCP ()) } }
    Scope (\_SB.CPUS.C001) { Method (_CPC) { Return (\_SB.CPCP ()) } }
    Scope (\_SB.CPUS.C002) { Method (_CPC) { Return (\_SB.CPCP ()) } }
    Scope (\_SB.CPUS.C003) { Method (_CPC) { Return (\_SB.CPCP ()) } }
#endif

#ifdef CRITICAL
    Scope (\_TZ)
    {
        ThermalZone (TZ00)
        {
            Method (_TMP) { Return (3832) }    // 110.0 C
            Method (_CRT) { Return (3782) }    // 105.0 C
        }
    }
#endif
}
