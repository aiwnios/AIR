# Shared scalar lowering tests

This pilot covers six signed 64-bit binary operations in native C23 and the
native x86-64 HolyC adapter. Frontend storage, serialized CIR and the callable
ABI are unchanged. Wider, unsigned, floating-point, pointer, aggregate and
other operations keep their existing paths.

The descriptor and C23 runtime tests run in ordinary AIR C23 test builds,
without enabling the experimental lowering. For a trace build of standalone
AIR, add `-DAIR_TEST_SHARED_CIR_TRACE=ON` to a configuration that also enables
`AIR_BUILD_C23` and `AIR_BUILD_TESTS`. Run the descriptor and C23 checks with
`ctest --test-dir <build> -R shared_cir --output-on-failure`.

To exercise both adapters from the monorepo on Linux x86-64:

```sh
cmake -S . -B build/shared-cir -G Ninja -DAIWN_BUILD_AIRCC=ON \
  -DAIR_TEST_SHARED_CIR_TRACE=ON -DAIWN_SKIP_BOOTSTRAP=ON \
  -DAIWN_RUNTIME_OUTPUT_DIRECTORY="$PWD/build/shared-cir"
cmake --build build/shared-cir --target aircc aiwnios test_air_shared_cir
ctest --test-dir build/shared-cir -R shared_cir --output-on-failure
```

The test option enables trace level 2 on both frontends. The separate HolyC
test bootstraps a matching HCRT in a private temporary drive. The C23 test has
no HolyC dependency. Both tests compare actual native output with the host C
oracle at two optimization levels. The trace checks require all six named
operations and verify that the exercised unsigned and narrow functions do not
take the shared path.

Manual builds can still use the host compiler definitions
`-DAIR_EXPERIMENTAL_SHARED_CIR_SCALAR=1` for lowering without traces, or
`-DAIR_EXPERIMENTAL_SHARED_CIR_SCALAR=2` to trace it. Run the same script
directly with `--aircc <path>` and/or
`--aiwnios <path> --hcrt-dir <matching drive>`, adding `--require-trace` to
check a trace build.

## Optional columnar batch

Add `-DAIR_EXPERIMENTAL_SHARED_CIR_COLUMNS=1` to the opt-in scalar build to
exercise the same semantics through common in-memory storage. Run the separate
`check_columns.py` with the same arguments to require both live consumer traces. The separate
`test_columns.c` fixture exercises capacity, identity, phase, cursor,
unsupported type, and reuse boundaries (compile it with ASan/UBSan as needed).

Here “Apter-style” means a small bounded struct-of-arrays: separate columns
for execution order, operation, result and operand types, and operand IDs.
The producer records copyable scalar data with 1-based stable slot IDs;
the monotonic consumer visits them where the old backend would emit the
instruction. An out-of-band source ID checks identity. There are no owned
frontend pointers, per-item allocation, IR motion, or new serialization.
The AIR dependency scheduler's Apter-64 bitmasks remain separate.

AIRcc stages up to 32 qualified signed I64 candidates per active CFG block
while retaining the original control-flow and symbol/lvalue state. HolyC
copies at most 32 candidates during its existing dense active-order scan,
then verifies the actual typed stack operands at the original lowering
site before emitting. The borrowed parser arena still lives only for the
existing handoff. A failed/stale candidate, unsupported instruction, or
full batch takes the exact old path. Current native x86-64 admission has
no effect on other ports, floating point, pointer arithmetic, atomics,
register bindings, mixed-mode calls, or an ABI choice.

This is a common in-memory lowering batch for a real subset, not a fully
shared arena, CFG, or frontend. The next step is a common indexed block
and value identity contract supporting branch/phi and stable external
references under existing lifetimes, before moving more operations.
