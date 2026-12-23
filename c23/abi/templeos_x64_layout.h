#ifndef AIR_C23_TEMPLEOS_X64_LAYOUT_H
#define AIR_C23_TEMPLEOS_X64_LAYOUT_H

/* Private TempleOS scalar stack layout; not an ABI selector or emitter. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    TOS_X64_SLOT_BYTES = 8,
    TOS_X64_DEFAULT_MAX_POP = 32760, /* original signed-byte bound, rounded to slots */
};

typedef enum {
    TOS_X64_OK, TOS_X64_BAD_INPUT, TOS_X64_UNSUPPORTED_TYPE,
    TOS_X64_BAD_CLEANUP, TOS_X64_STACK_TOO_LARGE,
} TosX64Status;

typedef enum {
    TOS_X64_POP_DEFAULT, TOS_X64_POP_CALLER, TOS_X64_POP_CALLEE,
} TosX64Cleanup;

typedef enum {
    /* Integers <=64 bits and pointers are word slots. For F64 use IEEE
     * binary64 payload bits in the slot; the ABI returns all scalars in RAX. */
    TOS_X64_VOID, TOS_X64_INT, TOS_X64_PTR, TOS_X64_F64_BITS,
} TosX64Class;

typedef struct {
    const TosX64Class *named;
    size_t named_count;
    const TosX64Class *tail; /* caller's actual operands, after language conversions */
    size_t tail_count;
    bool variadic;
    TosX64Class result;
    TosX64Cleanup cleanup;
} TosX64Signature;

typedef struct {
    size_t named_count, tail_count;
    bool variadic;
    int32_t stack_arg_bytes; /* excludes return address, frame and caller-owned padding */
    int32_t caller_pop_bytes;
    uint16_t callee_pop_bytes; /* 0 => plain RET */
    int32_t argc_entry_offset, argv_entry_offset; /* -1 if fixed; argv is inline */
} TosX64Layout;

typedef enum { TOS_X64_NAMED, TOS_X64_ARGC, TOS_X64_TAIL } TosX64SlotKind;
typedef struct {
    int32_t entry_offset; /* relative to RSP at callee entry */
    int32_t frame_offset; /* relative to RBP after the conventional push/mov */
    size_t push_index;    /* zero = first slot pushed; excludes pads/temporary address */
} TosX64Slot;

/* Validates the whole signature before producing a plan; leaves out unchanged
 * on error. Here a variadic definition can request the fixed portion with an
 * empty tail; only its incoming named/argc/argv locations should be consumed. */
TosX64Status tos_x64_plan(const TosX64Signature *sig, TosX64Layout *out);
/* Reads a slot from an otherwise valid layout; leaves out unchanged on error. */
TosX64Status tos_x64_locate_slot(const TosX64Layout *layout, TosX64SlotKind kind,
                                 size_t index, TosX64Slot *out);

#endif
