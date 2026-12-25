#pragma once

/* Access the native TLS block once per guest function. Passing that same
 * pointer into the shared dispatch helper also avoids thousands of inlined
 * copies of the resolver, diagnostics, flag handoff and miss path. */
#ifdef RECOMP_LOCAL_REGS
#error The Focom context adapter owns the register aliases
#endif
#ifdef FOCOM_CAMERA_METHODS
#include "native_geometry.h"
#endif
#undef FOCOM_CPU
#define FOCOM_CPU (*focom_local)
#undef RECOMP_REGS_LOCALS
#define RECOMP_REGS_LOCALS FocomCpu *const focom_local = &focom_cpu;

#ifdef FOCOM_INDEXED_ICALL
#include "indirect.h"
#pragma push_macro("RECOMP_RESOLVE_SITE")
#undef RECOMP_RESOLVE_SITE
#define RECOMP_RESOLVE_SITE(va) focom_resolve_call(va)
#endif
static __declspec(noinline) void focom_icall(FocomCpu *focom_local, uint32_t target,
                                             uint32_t _flag_k, uint32_t _flag_a,
                                             uint32_t _flag_b, uint32_t _cf) {
    RECOMP_ICALL_P(target, PUSH32);
}
#ifdef FOCOM_INDEXED_ICALL
#pragma pop_macro("RECOMP_RESOLVE_SITE")
#endif
#undef RECOMP_ICALL
#define RECOMP_ICALL(target) focom_icall(focom_local, (target), _flag_k, _flag_a, _flag_b, _cf)
