# drivers/acpi

`acpica/` is Intel's ACPICA interpreter core (see `acpica/NOTICE`), `osl.c` what it
asks of a system, `battery.c` its user: batteries and the adapter in
`/sys/class/power_supply`, with `ranix.acpi_battery=1`. `ec_events.c` asks the embedded
controller what happened (power button, lid) and runs its `_Qxx` methods
(`tests/ecevents.py`).

ACPI mode, GPEs and `_INI`/`_REG` methods are not run. `osl.c` says what a method
may write: memory outside the kernel's RAM and the embedded controller, nothing else.

Host check (Pi, userspace): the same release builds as `acpiexec`
(`generate/unix`, `NOWERROR=TRUE` for GCC 13) and loads Casper's DSDT: 5020
objects, 216 devices, 127 regions, 1469 methods, 31 `_INI` run in simulation;
one unresolved name, `\_PR.EPCS`, defined in an SSDT.
