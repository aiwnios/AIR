# Indexed label-table dispatch (retired experiment)

The optional x86-64 SysV indexed memory jump matcher was retired after
matched tests on Lua and CPython. See [the build-time selector audit](build-time-selector-audit.md)
for the measurements. The ordinary computed-goto lowering, graph allocation
for verified address-taken labels, label masking and scaled jump encoder
are independent and remain available. The removed selector bit stays reserved.
