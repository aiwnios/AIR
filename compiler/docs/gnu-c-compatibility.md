# GNU C compatibility

The GNU modes support extensions by implementing their C and target-ABI
semantics in aircc. Features are not claimed merely because a spelling parses.
Strict standard modes remain independent. [Linux uses GNU C11][linux];
[TinyCC][tinycc] exercises additional GNU and historical C features that are
useful compatibility tests but are not necessarily kernel requirements.

| Feature | Evidence / limit |
| --- | --- |
| GNU omitted-middle conditional | Runtime single evaluation, short-circuit and conversion; static initializers for known addresses. |
| Flexible-array static initializers | Per-object payload and ELF object extent without changing nominal type size; nested and automatic extension cases diagnosed. |
| GNU void/function size and byte arithmetic | Runtime and relocation-backed initializers; strict mode rejects these GNU cases. |
| K&R identifier-list definitions | GNU99/C17-era parser and promoted argument ABI; C23 rejects them. |
| GNU scalar bit intrinsics | Native ctz/clz/popcount and byte swap with reference tests. |
| Extended asm | Native operands, local fixed registers, `asm goto` branch edges and outputs, and balanced side sections. This is not the whole constraint language. |
| GNU local labels and computed goto | Lexical label binding, label addresses and computed dispatch; native tests include shadowing and relative jump tables. |
| GNU builtins | Native type-generic add/sub/mul overflow, explicit memory builtins and SysV varargs. Overflow differential covers mixed signed widths and native destination updates. More builtins, including kernel object-size inference, remain. |
| Kernel compiler modes | Native ELF high-half relocations and integer-only register codegen; the self-built compiler emitted device-table offsets; the full PVH kernel build and boot are still pending. |

Compare a pinned real-project gate with targeted GCC/Clang differentials:
run both successful and failing cases, check actual execution or ABI when
applicable, and verify kernel target object provenance. Do not mask an
unimplemented option or make availability probes claim an unsupported
feature. The [GCC extension reference][gcc] is useful for establishing
which behaviors are extensions and what each promises.

[linux]: https://docs.kernel.org/process/programming-language.html
[tinycc]: ../tests/c23/realbuild/README.md
[gcc]: https://gcc.gnu.org/onlinedocs/gcc/Syntax-Extensions.html
