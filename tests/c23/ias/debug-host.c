#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <unwind.h>

extern int gated_debug_outer(int);

static _Unwind_Reason_Code visit(struct _Unwind_Context *ctx, void *data) {
    int *found = data;
    uintptr_t pc = _Unwind_GetIP(ctx);
    Dl_info info;
    if (pc && dladdr((void *)(pc - 1), &info) && info.dli_sname) {
        if (!strcmp(info.dli_sname, "gated_debug_leaf"))
            *found |= 1;
        if (!strcmp(info.dli_sname, "gated_debug_outer"))
            *found |= 2;
    }
    return _URC_NO_REASON;
}

int check_unwind(void) {
    int found = 0;
    _Unwind_Backtrace(visit, &found);
    return found == 3 ? 9 : -1000;
}

int main(void) {
    return gated_debug_outer(37) != 220;
}
