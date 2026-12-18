# GNU C range designators

A nontrivial `[first ... last]` initializer range expands to the selected
subobjects. Multiple ranges in a designator expand in subobject order, and
the next implicit initializer starts after the last selected position.
A range containing one index behaves as an ordinary designator.

For an automatic object, a nonconstant range value has one evaluation per
execution of the enclosing initializer. Scalar values stay in typed CIR
temporaries; arrays and records are snapshotted into a temporary object so
subsequent stores do not silently reread their source. Independent clauses
have independent values. The winning initializer tree is built before CIR
lowering, so a fully replaced saved value is not evaluated. As with GCC, a
nested override of an opaque saved aggregate replaces that copy; constant
braced values instead permit a member-wise overlay. Constant copies have
independent initializer trees, including strings and relocatable pointers.

Static range clauses are checked as written, even when overridden. They
produce the normal static data image, with padding, zero-fill and symbol
addends as appropriate, with no runtime evaluation. A separate CTest
compares GNU C range forms against GCC at O0/O2, including side effects,
partial and complete overrides, packed bit fields, nested ranges, array
stride and relocation data.

A pinned Linux v6.12 use is `DEFINE_HASHTABLE` in `kernel/workqueue.c`:
each element has a constant braced null pointer rather than a runtime
value. This frontend feature does not require changing that macro.
