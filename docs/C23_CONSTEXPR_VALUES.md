# C23 constant initializer values

A constexpr initializer checks representability before the implicit
assignment conversion. An integer destination requires an integer constant
expression. When a string initializes a constexpr array, code units have
the literal's original signedness (including the plain-char compiler option
and C23's unsigned UTF-8 element type); silently copying an out-of-range
representation is not allowed. Explicit casts still perform a conversion
before the initializer constraint is applied.

A compatible copy of a named constexpr record preserves the constant value
of its members. This supports reading a floating member through chains of
constant record objects and preserving implicitly zero-initialized members.
A file-scope constexpr object has internal linkage, which a later
compatible extern declaration inherits.

Typed initializer conversion errors can continue checking following
declarations and subexpressions. This recovery is limited to cases with
a known result type; syntax and other fatal errors remain fail-fast.
A frontend invocation with a recovered error still fails before producing
CIR, machine assembly, or an object.

The focused native test exercises diagnostics without object emission,
code-unit signedness, integer and IEEE representation checks, chained
aggregate copies, and two independently linked objects with the same
constexpr name. The pinned GCC DejaGnu suite also exercises original
`c23-constexpr-6.c`, `-7.c`, `-9.c`, and `-10.c`. The original
`c23-constexpr-2a.c` execution case supplies `-2b.c` as a second
translation unit.
