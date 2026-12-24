// Small libc differences between the hosts (glibc on Linux handhelds and PCs, bionic on Android; docs/android.md).
// Included instead of <execinfo.h>.
#pragma once
#if defined(__ANDROID__) && __ANDROID_API__ < 33
// bionic has backtrace() only from API 33: the same through the unwinder (diagnostics only)
#include <stdlib.h>
#include <unwind.h>
struct PalBtState { void** out; int max, n; };
static inline _Unwind_Reason_Code pal_bt_step(struct _Unwind_Context* c, void* arg)
{
    PalBtState* s = (PalBtState*)arg;
    if (s->n >= s->max) return _URC_END_OF_STACK;
    s->out[s->n++] = (void*)_Unwind_GetIP(c);
    return _URC_NO_REASON;
}
static inline int backtrace(void** out, int max)
{
    PalBtState s = {out, max, 0};
    _Unwind_Backtrace(pal_bt_step, &s);
    return s.n;
}
static inline char** backtrace_symbols(void* const*, int) { return nullptr; }   // callers print raw pcs when null
#else
#include <execinfo.h>
#endif
