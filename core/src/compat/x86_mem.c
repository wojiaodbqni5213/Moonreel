/* x86_mem.c — flat 4 GiB guest address space backed by host reservation. C99. */
#include "vgemu/compat/x86_32.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#ifndef MAP_ANONYMOUS
#ifdef MAP_ANON
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#endif

static int host_reserve(X86Mem *m, size_t size) {
#ifdef _WIN32
    void *p = VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) return -1;
    m->base = (uint8_t *)p;
    return 0;
#else
    void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return -1;
    m->base = (uint8_t *)p;
    return 0;
#endif
}

static int host_commit(X86Mem *m, uint32_t addr, uint32_t size) {
#ifdef _WIN32
    void *p = VirtualAlloc(m->base + addr, size, MEM_COMMIT, PAGE_READWRITE);
    return p ? 0 : -1;
#else
    void *p = mmap(m->base + addr, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return p == MAP_FAILED ? -1 : 0;
#endif
}

static void host_decommit(X86Mem *m, uint32_t addr, uint32_t size) {
#ifdef _WIN32
    VirtualFree(m->base + addr, size, MEM_DECOMMIT);
#else
    mmap(m->base + addr, size, PROT_NONE,
         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
#endif
}

static inline void bit_set(uint8_t *bm, uint32_t idx) { bm[idx >> 3] |= (uint8_t)(1u << (idx & 7)); }
static inline void bit_clr(uint8_t *bm, uint32_t idx) { bm[idx >> 3] &= (uint8_t)~(1u << (idx & 7)); }
static inline int bit_get(const uint8_t *bm, uint32_t idx) { return (bm[idx >> 3] >> (idx & 7)) & 1; }

X86Mem *x86mem_create(void) {
    X86Mem *m = (X86Mem *)calloc(1, sizeof(X86Mem));
    if (!m) return NULL;
    m->page_count = X86_ADDR_LIMIT / X86_PAGE_SIZE;
    m->committed = (uint8_t *)calloc(m->page_count / 8, 1);
    m->prot = (uint8_t *)calloc(m->page_count, 1);
    if (!m->committed || !m->prot) { free(m->committed); free(m->prot); free(m); return NULL; }
    if (host_reserve(m, (size_t)X86_ADDR_LIMIT) != 0) {
        free(m->committed); free(m->prot); free(m); return NULL;
    }
    m->reservation_ok = 1;
    return m;
}

void x86mem_destroy(X86Mem *m) {
    if (!m) return;
#ifdef _WIN32
    if (m->base) VirtualFree(m->base, 0, MEM_RELEASE);
#else
    if (m->base) munmap(m->base, (size_t)X86_ADDR_LIMIT);
#endif
    free(m->committed); free(m->prot); free(m);
}

int x86mem_map(X86Mem *m, uint32_t addr, uint32_t size, uint32_t prot) {
    if (!m || !m->reservation_ok) return -1;
    if (size == 0) return 0;
    if ((uint64_t)addr + size > X86_ADDR_LIMIT) return -1;
    uint32_t a0 = addr & ~(X86_PAGE_SIZE - 1);
    uint32_t a1 = (uint32_t)(((uint64_t)addr + size + X86_PAGE_SIZE - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1));
    uint32_t p0 = a0 / X86_PAGE_SIZE, p1 = a1 / X86_PAGE_SIZE;
    /* find contiguous uncommitted runs and commit them */
    uint32_t p = p0;
    while (p < p1) {
        if (bit_get(m->committed, p)) { p++; continue; }
        uint32_t q = p;
        while (q < p1 && !bit_get(m->committed, q)) q++;
        if (host_commit(m, p * X86_PAGE_SIZE, (q - p) * X86_PAGE_SIZE) != 0) return -1;
        for (uint32_t i = p; i < q; i++) { bit_set(m->committed, i); m->prot[i] = X86_PROT_NONE; m->mapped_pages++; }
        m->committed_bytes += (uint64_t)(q - p) * X86_PAGE_SIZE;
        p = q;
    }
    for (uint32_t i = p0; i < p1; i++) m->prot[i] = (uint8_t)prot;
    return 0;
}

int x86mem_unmap(X86Mem *m, uint32_t addr, uint32_t size) {
    if (!m || !m->reservation_ok) return -1;
    uint32_t a0 = addr & ~(X86_PAGE_SIZE - 1);
    uint64_t end = (uint64_t)addr + size;
    if (end > X86_ADDR_LIMIT) end = X86_ADDR_LIMIT;
    uint32_t p0 = a0 / X86_PAGE_SIZE, p1 = (uint32_t)((end + X86_PAGE_SIZE - 1) / X86_PAGE_SIZE);
    for (uint32_t p = p0; p < p1; p++) {
        if (bit_get(m->committed, p)) {
            bit_clr(m->committed, p); m->prot[p] = X86_PROT_NONE; m->mapped_pages--;
            m->committed_bytes -= X86_PAGE_SIZE;
            host_decommit(m, p * X86_PAGE_SIZE, X86_PAGE_SIZE);
        }
    }
    return 0;
}

int x86mem_protect(X86Mem *m, uint32_t addr, uint32_t size, uint32_t prot) {
    if (!m || !m->reservation_ok) return -1;
    uint32_t a0 = addr & ~(X86_PAGE_SIZE - 1);
    uint64_t end = (uint64_t)addr + size;
    if (end > X86_ADDR_LIMIT) end = X86_ADDR_LIMIT;
    uint32_t p0 = a0 / X86_PAGE_SIZE, p1 = (uint32_t)((end + X86_PAGE_SIZE - 1) / X86_PAGE_SIZE);
    for (uint32_t p = p0; p < p1; p++) {
        if (!bit_get(m->committed, p)) return -1;
        uint8_t old = m->prot[p];
        m->prot[p] = (uint8_t)prot;
        if ((old & X86_PROT_WRITE) && !(prot & X86_PROT_WRITE)) m->prot[p] = (uint8_t)prot;
    }
    return 0;
}

int x86mem_query(X86Mem *m, uint32_t addr, uint32_t *base, uint32_t *size, uint32_t *prot) {
    if (!m || !m->reservation_ok || addr >= X86_ADDR_LIMIT) return 0;
    uint32_t p = addr / X86_PAGE_SIZE;
    if (!bit_get(m->committed, p)) return 0;
    uint32_t p0 = p, p1 = p + 1;
    while (p0 > 0 && bit_get(m->committed, p0 - 1)) p0--;
    while (p1 < m->page_count && bit_get(m->committed, p1)) p1++;
    if (base) *base = p0 * X86_PAGE_SIZE;
    if (size) *size = (p1 - p0) * X86_PAGE_SIZE;
    if (prot) *prot = m->prot[p];
    return 1;
}

int x86mem_is_mapped(const X86Mem *m, uint32_t addr, uint32_t len) {
    if (!m || !m->reservation_ok || len == 0) return 0;
    if ((uint64_t)addr + len > X86_ADDR_LIMIT) return 0;
    uint32_t p0 = addr / X86_PAGE_SIZE, p1 = (uint32_t)(((uint64_t)addr + len - 1) / X86_PAGE_SIZE);
    for (uint32_t p = p0; p <= p1; p++) if (!bit_get(m->committed, p)) return 0;
    return 1;
}

uint8_t *x86mem_ptr(X86Mem *m, uint32_t addr) { return m->base + addr; }

int x86mem_read(const X86Mem *m, uint32_t addr, void *dst, uint32_t n) {
    if (!x86mem_is_mapped(m, addr, n)) return -1;
    memcpy(dst, m->base + addr, n);
    return 0;
}

int x86mem_write(X86Mem *m, uint32_t addr, const void *src, uint32_t n) {
    if (!x86mem_is_mapped(m, addr, n)) return -1;
    uint32_t p0 = addr / X86_PAGE_SIZE, p1 = (uint32_t)(((uint64_t)addr + n - 1) / X86_PAGE_SIZE);
    for (uint32_t p = p0; p <= p1; p++) if (!(m->prot[p] & X86_PROT_WRITE)) return -1;
    memcpy(m->base + addr, src, n);
    return 0;
}
