# Laptop I2C

The ACPI scan groups I2cSerialBus resources by controller. Intel LPSS registers
DesignWare adapters through PCI or ACPI. Each adapter serializes combined transfers.
The controller uses FIFO interrupts and bounded waits, and rejects I/O while suspended.

Run `bash tools/test/hardware/i2c_hid.sh` to check the message and descriptor path on a host
adapter. The test covers a combined write/read, malformed reply, NACK, timeout and
successful retry. It does not exercise a physical controller or ACPI firmware.
After building the ISO, add `--qemu` to test ACPI discovery with a synthetic SSDT.

For a real laptop, run `make iso && make iso-i2c-hid-self-test` and boot the resulting
`ocarina-i2c-hid-self-test.iso`. On unbound PNP0C50 or ACPI0C50 clients the diagnostic
queries the HID descriptor register through ACPI _DSM function 1, reads the 30-byte
descriptor, then logs its vendor and product IDs or the error. Record the controller PCI
ID, firmware and descriptor output. No client means the hardware check was skipped.

This is a discovery and transfer diagnostic. Touchpad report delivery, GPIO interrupt
routing for HID clients, multitouch and gestures are separate input work.
