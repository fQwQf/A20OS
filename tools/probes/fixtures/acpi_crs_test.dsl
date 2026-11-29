/*
 * ACPI _CRS refresh fixture for tools/probes/acpi_hotplug_gate.py.
 *
 * TST0 is present from boot under the memory-hotplug container.  Its _CRS
 * changes when DIMM slot 0 becomes present (MP00._STA returns 0x0F after the
 * QEMU pc-dimm is hot-added), while TST0 itself remains present.  That is the
 * condition needed to exercise firmware_device_refresh()'s resource-difference
 * rebind path rather than a mere device add.
 *
 * The two resource templates live on holder devices because ASL only permits
 * the ResourceTemplate() macro in reserved _CRS objects.  The holders have no
 * _HID, so firmware discovery does not publish devices for them.
 *
 * The binary is committed as acpi_crs_test.aml so the gate does not require
 * iasl; regenerate with:
 *   iasl -tc tools/probes/fixtures/acpi_crs_test.dsl
 */
DefinitionBlock ("", "SSDT", 2, "A20OS", "CRSTST", 0x00000001)
{
    External (\_SB.MHPC, DeviceObj)
    External (\_SB.MHPC.MP00._STA, MethodObj)

    Scope (\_SB.MHPC)
    {
        Device (TST0)
        {
            Name (_HID, "PNP0C0F")
            Name (_UID, 0)

            Device (BOOT)
            {
                Name (_ADR, 0)
                Name (_CRS, ResourceTemplate ()
                {
                    IO (Decode16,
                        0x1234,
                        0x1234,
                        0x01,
                        0x10,
                        )
                })
            }

            Device (HOT)
            {
                Name (_ADR, 1)
                Name (_CRS, ResourceTemplate ()
                {
                    IO (Decode16,
                        0x1244,
                        0x1244,
                        0x01,
                        0x20,
                        )
                })
            }

            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }

            Method (_CRS, 0, NotSerialized)
            {
                If (LEqual (\_SB.MHPC.MP00._STA (), 0x0F))
                {
                    Return (\_SB.MHPC.TST0.HOT._CRS)
                }
                Return (\_SB.MHPC.TST0.BOOT._CRS)
            }
        }
    }
}
