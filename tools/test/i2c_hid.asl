DefinitionBlock ("", "SSDT", 2, "OCARIA", "I2CTEST", 1)
{
    Scope (\_SB) {
        Device (I2CT) {
            Name (_HID, "OCA0001")
            Device (TPAD) {
                Name (_HID, "PNP0C50")
                Name (_UID, 1)
                Name (_CRS, ResourceTemplate () {
                    I2cSerialBusV2 (0x002C, ControllerInitiated, 400000, AddressingMode7Bit,
                        "\\_SB.I2CT", 0, ResourceConsumer, , Exclusive, )
                })
            }
            Device (OFF0) {
                Name (_HID, "PNP0C50")
                Name (_UID, 2)
                Name (_STA, Zero)
                Name (_CRS, ResourceTemplate () {
                    I2cSerialBusV2 (0x0038, ControllerInitiated, 100000, AddressingMode7Bit,
                        "\\_SB.I2CT", 0, ResourceConsumer, , Exclusive, )
                })
            }
        }
    }
}
