// Interface between the engine and the native FEXCore library. The engine
// serializes compilation, task lifetime and invalidation with mm.lock.
#pragma once
#include <stddef.h>
#include <pthread.h>
#include "vcpu.h"
#define X86_LIMIT (1ull << 47)
#define FEX_BASE 0xb00000000000ull
#define FEX_CHUNK 16384
typedef struct fex_context fex_context;
typedef struct fex_thread fex_thread;
// Exported from FEXCore, whose own definitions are hidden (Sources/FEXCore/SwiftPM.h)
#define FEX_API __attribute__((visibility("default")))
#ifdef __cplusplus
extern "C" {
#endif
extern int vm_stats;
FEX_API void fex_print_stats(void);
void *fex_map_frame(mm_t *m, uint64_t va);
FEX_API void fex_enter(fex_thread *t, pthread_mutex_t *lock);
void *fex_map(mm_t *m, uint64_t va, int prot);
int fex_watch(mm_t *m, uint64_t pc, uint64_t *seen);
const uint8_t *fex_fetch(mm_t *m, uint64_t va, int *writable);
int user_read(mm_t *m, uint64_t va, void *data, size_t n);
int user_write(mm_t *m, uint64_t va, const void *data, size_t n);
FEX_API fex_context *fex_create(mm_t *m);
FEX_API void fex_destroy(fex_context *c);
FEX_API fex_thread *fex_start(fex_context *c, regs_t *r, fex_thread *parent, uint64_t flags, uint64_t sp, uint64_t tls);
FEX_API void fex_stop(fex_thread *t);
FEX_API void fex_invalidate(fex_context *c, uint64_t begin, uint64_t end);
FEX_API void fex_poll(fex_thread *t);
FEX_API uint64_t fex_site(fex_context *c, uint64_t from, uint64_t to);
FEX_API uint64_t fex_target(fex_thread *t, uint64_t pc);
FEX_API int fex_svc(fex_thread *t, int op, regs_t *r, uint64_t *addr);
FEX_API void fex_spill(fex_thread *t, regs_t *r);
FEX_API uint64_t fex_call(fex_thread *t, uint64_t *args, uint64_t *sp);
FEX_API void fex_result(fex_thread *t, uint64_t value);
FEX_API void fex_restart(fex_thread *t);
FEX_API int fex_arch_prctl(fex_thread *t, uint64_t op, uint64_t arg);
FEX_API int fex_signal(fex_thread *t, int sig, uint64_t handler, uint64_t flags, uint64_t restorer,
               uint64_t mask, uint64_t alt, uint64_t size, const void *info);
FEX_API int fex_sigreturn(fex_thread *t, uint64_t *mask, uint64_t *alt, uint64_t *size);
#ifdef __cplusplus
}
#endif
