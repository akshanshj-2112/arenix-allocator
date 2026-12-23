/*
 * ra_hooks.c - counts allocator-hygiene events made by the submission.
 *
 * Linked into the (non-sanitizer) test binary only. Because the submission
 * is linked statically into the same executable, these definitions take the
 * place of glibc's symbols for every call made from submission code (C, C++
 * operator new, and Rust's System allocator all end up here).
 *
 * Calls made inside glibc itself (e.g. glibc malloc using mmap internally)
 * use internal aliases and are not counted, which is what we want: a single
 * malloc from the submission counts once, not twice.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include "ra_hooks.h"

extern void* __libc_malloc(size_t);
extern void* __libc_calloc(size_t, size_t);
extern void* __libc_realloc(void*, size_t);
extern void  __libc_free(void*);
extern void* __libc_memalign(size_t, size_t);

ra_hook_counters_t ra_hooks;

#define BUMP(field) __atomic_fetch_add(&ra_hooks.field, 1, __ATOMIC_RELAXED)
#define ADD(field, v) __atomic_fetch_add(&ra_hooks.field, (v), __ATOMIC_RELAXED)
#define SUB(field, v) __atomic_fetch_sub(&ra_hooks.field, (v), __ATOMIC_RELAXED)

/* ---- malloc family ---------------------------------------------------- */
void* malloc(size_t n) {
    void* p = __libc_malloc(n);
    BUMP(malloc_calls);
    if (p) ADD(malloc_live, 1);
    return p;
}
void* calloc(size_t a, size_t b) {
    void* p = __libc_calloc(a, b);
    BUMP(malloc_calls);
    if (p) ADD(malloc_live, 1);
    return p;
}
void* realloc(void* old, size_t n) {
    void* p = __libc_realloc(old, n);
    BUMP(malloc_calls);
    if (!old && p) ADD(malloc_live, 1);
    if (old && !n && !p) SUB(malloc_live, 1);
    return p;
}
void free(void* p) {
    if (p) { BUMP(free_calls); SUB(malloc_live, 1); }
    __libc_free(p);
}
void* memalign(size_t al, size_t n) {
    void* p = __libc_memalign(al, n);
    BUMP(malloc_calls);
    if (p) ADD(malloc_live, 1);
    return p;
}
void* aligned_alloc(size_t al, size_t n) { return memalign(al, n); }
int posix_memalign(void** out, size_t al, size_t n) {
    if (al < sizeof(void*) || (al & (al - 1))) return EINVAL;
    void* p = memalign(al, n);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}
void* valloc(size_t n) { return memalign((size_t)sysconf(_SC_PAGESIZE), n); }
void* pvalloc(size_t n) {
    size_t ps = (size_t)sysconf(_SC_PAGESIZE);
    return memalign(ps, (n + ps - 1) & ~(ps - 1));
}

/* ---- memory-mapping system calls -------------------------------------- */
void* mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off) {
    BUMP(syscalls);
    long r = syscall(SYS_mmap, addr, len, prot, flags, fd, off);
    if (r != -1) ADD(mapped_live, len);
    return (void*)r;
}
void* mmap64(void* addr, size_t len, int prot, int flags, int fd, off_t off) {
    return mmap(addr, len, prot, flags, fd, off);
}
int munmap(void* addr, size_t len) {
    BUMP(syscalls);
    long r = syscall(SYS_munmap, addr, len);
    if (r == 0) SUB(mapped_live, len);
    return (int)r;
}
void* mremap(void* old, size_t old_len, size_t new_len, int flags, ...) {
    BUMP(syscalls);
    void* new_addr = NULL;
    if (flags & MREMAP_FIXED) {
        va_list ap;
        va_start(ap, flags);
        new_addr = va_arg(ap, void*);
        va_end(ap);
    }
    long r = syscall(SYS_mremap, old, old_len, new_len, flags, new_addr);
    if (r != -1) { SUB(mapped_live, old_len); ADD(mapped_live, new_len); }
    return (void*)r;
}
int madvise(void* addr, size_t len, int advice) {
    BUMP(syscalls);
    return (int)syscall(SYS_madvise, addr, len, advice);
}
int mprotect(void* addr, size_t len, int prot) {
    BUMP(syscalls);
    return (int)syscall(SYS_mprotect, addr, len, prot);
}
int mlock(const void* addr, size_t len) {
    BUMP(syscalls);
    return (int)syscall(SYS_mlock, addr, len);
}
int munlock(const void* addr, size_t len) {
    BUMP(syscalls);
    return (int)syscall(SYS_munlock, addr, len);
}
int brk(void* addr) {
    BUMP(syscalls);
    long r = syscall(SYS_brk, addr);
    return (r == (long)addr) ? 0 : -1;
}
void* sbrk(intptr_t inc) {
    BUMP(syscalls);
    void* cur = (void*)syscall(SYS_brk, 0);
    if (inc == 0) return cur;
    void* want = (char*)cur + inc;
    void* got = (void*)syscall(SYS_brk, want);
    if (got != want) { errno = ENOMEM; return (void*)-1; }
    return cur;
}
