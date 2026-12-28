# What stops real Dyalog projects from loading?

A working scalar expression is not an application compatibility test. This
is a **capability audit**, not a claim that either project was run. It uses
public project documentation and small original AIRPL command-line probes;
neither application source nor an external Dyalog interpreter is needed here.

| Project | Published requirements | Observed AIRPL boundary |
|---|---|---|
| [Dyalog/vecdb](https://github.com/Dyalog/vecdb#readme) | Its README describes a columnar database with each shard's column files mapped to APL vectors. The documented entry point loads a Dyalog source file into a workspace and calls a namespace member. | AIRPL executes line-oriented scripts but does not implement Dyalog's object loading and namespace member model. `:Namespace Probe` is rejected and `⎕NS` is undefined. It has no exposed memory-mapped APL array facility; `⎕MAP` is undefined. This alone separates an in-memory gather/filter from vecdb's actual persistence requirements. |
| [Dyalog/Jarvis](https://dyalog.github.io/Jarvis/latest/concepts/) | Jarvis is instantiated as a Dyalog class and exposes APL functions as a web service. Its [operating guide](https://dyalog.github.io/Jarvis/latest/print_page/) describes class instances and the Conga communications component. JSON mode exchanges JSON and APL values. | `:Class Probe` is rejected; `⎕NEW` and `⎕JSON` are undefined. AIRPL has neither the class loader/member model nor a Dyalog-compatible Conga runtime. An explicitly declared scalar C function via `⎕FCALL` does not provide any of those facilities. |

Control cases: `+/1 2 3` produces `6`; `M←2 2⍴⍳4 ⋄ M[2;1]` produces `3`.
The project-specific blockers above are inferred from the documented runtime
requirements and verified missing features, not from an attempted launch.
Do not treat this as a complete dependency list. A future compatibility pass
should start with a versioned script loader and namespaces/classes; then add
project-specific system interfaces and independent integration tests. No
socket or HTTP implementation is part of this change.

Workspace introspection: [name classes and name lists](WORKSPACE-NAMES.md).
