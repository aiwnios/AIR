#include "templeos_x64_layout.h"

enum { FRAME_BYTES = 2 * TOS_X64_SLOT_BYTES }; /* return address + conventional saved RBP */

static bool scalar(TosX64Class cls) {
    return cls == TOS_X64_INT || cls == TOS_X64_PTR || cls == TOS_X64_F64_BITS;
}

static bool slot_count(size_t named, bool variadic, size_t tail, size_t *total) {
    /* Bound offsets and stack adjustments to signed disp32 (including a
     * conventional frame), before any multiplication or signature scan. */
    const size_t max = (INT32_MAX - FRAME_BYTES) / TOS_X64_SLOT_BYTES;
    if (named > max || tail > max - named || (variadic && named + tail == max))
        return false;
    *total = named + tail + (variadic ? 1u : 0u);
    return true;
}

TosX64Status tos_x64_plan(const TosX64Signature *s, TosX64Layout *out) {
    if (!s || !out || (!s->named && s->named_count) || (!s->tail && s->tail_count) ||
        (!s->variadic && s->tail_count))
        return TOS_X64_BAD_INPUT;
    if (s->result != TOS_X64_VOID && !scalar(s->result))
        return TOS_X64_UNSUPPORTED_TYPE;
    size_t total;
    if (!slot_count(s->named_count, s->variadic, s->tail_count, &total))
        return TOS_X64_STACK_TOO_LARGE;
    int32_t bytes = (int32_t)(total * TOS_X64_SLOT_BYTES);
    TosX64Cleanup cleanup = s->cleanup;
    if (cleanup == TOS_X64_POP_DEFAULT) {
        cleanup = !s->variadic && bytes <= TOS_X64_DEFAULT_MAX_POP
                  ? TOS_X64_POP_CALLEE : TOS_X64_POP_CALLER;
    } else if (cleanup != TOS_X64_POP_CALLEE && cleanup != TOS_X64_POP_CALLER) {
        return TOS_X64_BAD_CLEANUP;
    }
    /* Reject explicit callee-pop cases outside our fixed bounded contract.
     * Original argpop on variadics appears in special handwritten wrappers. */
    if (cleanup == TOS_X64_POP_CALLEE && (s->variadic || bytes > TOS_X64_DEFAULT_MAX_POP))
        return TOS_X64_BAD_CLEANUP;
    for (size_t i = 0; i < s->named_count; ++i)
        if (!scalar(s->named[i])) return TOS_X64_UNSUPPORTED_TYPE;
    for (size_t i = 0; i < s->tail_count; ++i)
        if (!scalar(s->tail[i])) return TOS_X64_UNSUPPORTED_TYPE;
    *out = (TosX64Layout){
        .named_count = s->named_count, .tail_count = s->tail_count, .variadic = s->variadic,
        .stack_arg_bytes = bytes,
        .caller_pop_bytes = cleanup == TOS_X64_POP_CALLER ? bytes : 0,
        .callee_pop_bytes = cleanup == TOS_X64_POP_CALLEE ? (uint16_t)bytes : 0,
        .argc_entry_offset = s->variadic
                             ? (int32_t)((s->named_count + 1) * TOS_X64_SLOT_BYTES) : -1,
        .argv_entry_offset = s->variadic
                             ? (int32_t)((s->named_count + 2) * TOS_X64_SLOT_BYTES) : -1,
    };
    return TOS_X64_OK;
}

TosX64Status tos_x64_locate_slot(const TosX64Layout *l, TosX64SlotKind kind,
                                 size_t index, TosX64Slot *out) {
    size_t total, slot;
    if (!l || !out || (!l->variadic && l->tail_count) ||
        !slot_count(l->named_count, l->variadic, l->tail_count, &total) ||
        l->stack_arg_bytes != (int32_t)(total * TOS_X64_SLOT_BYTES))
        return TOS_X64_BAD_INPUT;
    switch (kind) {
    case TOS_X64_NAMED:
        if (index >= l->named_count) return TOS_X64_BAD_INPUT;
        slot = index;
        break;
    case TOS_X64_ARGC:
        if (!l->variadic || index) return TOS_X64_BAD_INPUT;
        slot = l->named_count;
        break;
    case TOS_X64_TAIL:
        if (!l->variadic || index >= l->tail_count) return TOS_X64_BAD_INPUT;
        slot = l->named_count + 1 + index;
        break;
    default:
        return TOS_X64_BAD_INPUT;
    }
    *out = (TosX64Slot){
        .entry_offset = (int32_t)((slot + 1) * TOS_X64_SLOT_BYTES),
        .frame_offset = (int32_t)((slot + 2) * TOS_X64_SLOT_BYTES),
        .push_index = total - 1 - slot,
    };
    return TOS_X64_OK;
}
