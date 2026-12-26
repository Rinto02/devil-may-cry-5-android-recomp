/* Owner-local PE image mapping + IAT import binding for lifted code.
 * Maps the player's own exe sections at the preferred ImageBase when
 * possible (g_image_delta=0), else anywhere + relocations applied and
 * g_image_delta set. IAT slots are overwritten with synthetic dispatch
 * VAs (IMPORT_BASE + index*16); gen_runtime_support routes those to
 * recomp_bind_import()/recomp_call_import() in gen_import_adapter.cpp.
 * No game bytes leave the device; this file only parses PE headers. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define IMPORT_BASE 0x7f1000000000ULL
#ifdef __cplusplus
extern "C" {
#endif
extern int64_t g_image_delta;
extern int recomp_bind_import(int index, const char *dll, const char *name);
extern uint64_t recomp_data_import(const char *dll, const char *name);
extern uint64_t recomp_call_guest_proc(uint64_t va, uint64_t rcx,
                                       uint64_t rdx, uint64_t r8,
                                       uint64_t r9)
    __attribute__((weak));
/* TLS template for per-thread slot-0 copies (gen_runtime_support
 * ensure_tls_slot). Loader semantics: exe TLS index 0, template =
 * raw data + zero fill, callbacks run before entry. Census: TLS
 * present, callbacks 0, template 8 bytes -- but slot 0 was never
 * populated, so any thread_local access derefed null. */
const uint8_t *recomp_tls_template = 0;
uint32_t recomp_tls_template_size = 0;
uint32_t recomp_tls_zero_fill = 0;

static uint16_t r16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t r32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t r64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

typedef struct { char name[9]; uint32_t vsize, vaddr, raw_size, raw_ptr; } Sec;
static Sec secs[32]; static int nsec;
static const uint8_t *file_data; static size_t file_size;
static uint8_t *image; static uint64_t image_base; static uint32_t image_size;

static const uint8_t *rva_ptr(uint32_t rva) {
    if (rva < image_size) return image + rva;
    return NULL;
}
static uint32_t dir_rva(const uint8_t *opt, int idx, uint32_t *size) {
    uint32_t n = r32(opt + 108);
    if ((uint32_t)idx >= n) { *size = 0; return 0; }
    *size = r32(opt + 112 + idx * 8 + 4);
    return r32(opt + 112 + idx * 8);
}

static int bind_thunks(uint32_t int_rva, uint32_t iat_rva, const char *dll,
                       int *index) {
    int bound = 0;
    for (int i = 0; ; i++) {
        const uint8_t *tp = rva_ptr(int_rva + i * 8);
        uint8_t *slot = (uint8_t *)rva_ptr(iat_rva + i * 8);
        if (!tp || !slot) break;
        uint64_t thunk = r64(tp);
        if (!thunk) break;
        char namebuf[256];
        const char *name;
        if (thunk & (1ULL << 63)) {
            snprintf(namebuf, sizeof namebuf, "ordinal:%llu",
                     (unsigned long long)(thunk & 0xffff));
            name = namebuf;
        } else {
            const uint8_t *hn = rva_ptr((uint32_t)thunk);
            if (!hn) break;
            name = (const char *)hn + 2;
        }
        uint64_t data_va = recomp_data_import(dll, name);
        if (data_va) {  // vtable/vbtable/std-stream object, not a call
            memcpy(slot, &data_va, 8);
            bound++;
            (*index)++;
            continue;
        }
        uint64_t synth = IMPORT_BASE + (uint64_t)(*index) * 16;
        memcpy(slot, &synth, 8);
        if (recomp_bind_import(*index, dll, name)) bound++;
        (*index)++;
    }
    return bound;
}

/* Returns mapped base VA, or 0 on failure. Logs checkpoint lines. */
uint64_t recomp_map_image(const char *exe_path) {
    FILE *f = fopen(exe_path, "rb");
    if (!f) { fprintf(stderr, "checkpoint image_map=fail open %s\n", exe_path); return 0; }
    fseek(f, 0, SEEK_END); long fs = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *data = (uint8_t *)malloc(fs);
    if (!data || fread(data, 1, fs, f) != (size_t)fs) { fclose(f); return 0; }
    fclose(f);
    file_data = data; file_size = fs;
    if (fs < 0x40 || r16(data) != 0x5a4d) return 0;
    uint32_t nt = r32(data + 0x3c);
    if (nt + 24 > (uint32_t)fs || r32(data + nt) != 0x4550) return 0;
    const uint8_t *coff = data + nt + 4;
    nsec = r16(coff + 2); if (nsec > 32) nsec = 32;
    uint16_t opt_size = r16(coff + 16);
    const uint8_t *opt = coff + 20;
    if (r16(opt) != 0x20b) return 0; /* PE32+ only */
    image_base = r64(opt + 24);
    image_size = r32(opt + 56);
    uint32_t hdr_size = r32(opt + 60);
    const uint8_t *sec = opt + opt_size;
    for (int i = 0; i < nsec; i++) {
        const uint8_t *s = sec + i * 40;
        memcpy(secs[i].name, s, 8); secs[i].name[8] = 0;
        secs[i].vsize = r32(s + 8); secs[i].vaddr = r32(s + 12);
        secs[i].raw_size = r32(s + 16); secs[i].raw_ptr = r32(s + 20);
    }
    void *want = (void *)(uintptr_t)image_base;
    image = (uint8_t *)mmap(want, image_size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (image == MAP_FAILED)
        image = (uint8_t *)mmap(NULL, image_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (image == MAP_FAILED) {
        fprintf(stderr, "checkpoint image_map=fail mmap size=%u\n", image_size);
        return 0;
    }
    g_image_delta = (int64_t)((uint64_t)(uintptr_t)image - image_base);
    memcpy(image, data, hdr_size < (uint32_t)fs ? hdr_size : (uint32_t)fs);
    for (int i = 0; i < nsec; i++) {
        uint32_t n = secs[i].raw_size;
        if (secs[i].vaddr + n > image_size) n = image_size - secs[i].vaddr;
        if (secs[i].raw_ptr + n > (uint32_t)fs) n = fs - secs[i].raw_ptr;
        memcpy(image + secs[i].vaddr, data + secs[i].raw_ptr, n);
    }
    /* Relocations when not at preferred base. */
    if (g_image_delta) {
        uint32_t sz; uint32_t rr = dir_rva(opt, 5, &sz);
        uint32_t off = 0;
        while (rr && off + 8 <= sz) {
            const uint8_t *blk = rva_ptr(rr + off);
            if (!blk) break;
            uint32_t page = r32(blk), bsz = r32(blk + 4);
            if (bsz < 8) break;
            for (uint32_t e = 8; e + 2 <= bsz; e += 2) {
                uint16_t ent = r16(blk + e);
                if ((ent >> 12) == 10) { /* DIR64 */
                    uint8_t *p = (uint8_t *)rva_ptr(page + (ent & 0xfff));
                    if (p) { uint64_t v = r64(p) + (uint64_t)g_image_delta; memcpy(p, &v, 8); }
                }
            }
            off += bsz;
        }
    }
    /* Bind imports + delay imports into synthetic dispatch VAs. */
    int index = 0, bound = 0;
    uint32_t sz; uint32_t ir = dir_rva(opt, 1, &sz);
    for (int d = 0; ir; d++) {
        const uint8_t *desc = rva_ptr(ir + d * 20);
        if (!desc || !r32(desc + 12)) break;
        const char *dll = (const char *)rva_ptr(r32(desc + 12));
        uint32_t oft = r32(desc), ft = r32(desc + 16);
        bound += bind_thunks(oft ? oft : ft, ft, dll ? dll : "?", &index);
    }
    uint32_t dr = dir_rva(opt, 13, &sz);
    for (int d = 0; dr; d++) {
        const uint8_t *desc = rva_ptr(dr + d * 32);
        if (!desc || !r32(desc + 4)) break;
        const char *dll = (const char *)rva_ptr(r32(desc + 4));
        uint32_t iat = r32(desc + 12), intt = r32(desc + 16);
        bound += bind_thunks(intt ? intt : iat, iat, dll ? dll : "?", &index);
    }
    /* TLS directory (index 9): 40-byte IMAGE_TLS_DIRECTORY64 with
     * VAs (not RVAs): raw start/end, index ptr, callbacks ptr,
     * zero-fill size, characteristics. */
    {
        uint32_t tsz; uint32_t tr = dir_rva(opt, 9, &tsz);
        const uint8_t *td = tr ? rva_ptr(tr) : 0;
        if (td && tsz >= 40) {
            uint64_t raw0 = r64(td), raw1 = r64(td + 8);
            uint64_t idx_va = r64(td + 16), cb_va = r64(td + 24);
            recomp_tls_zero_fill = r32(td + 32);
            if (raw1 > raw0 && raw0 >= image_base &&
                raw1 - image_base <= image_size) {
                recomp_tls_template_size = (uint32_t)(raw1 - raw0);
                uint8_t *copy = (uint8_t *)malloc(
                    recomp_tls_template_size ? recomp_tls_template_size : 1);
                if (copy) {
                    memcpy(copy, image + (raw0 - image_base),
                           recomp_tls_template_size);
                    recomp_tls_template = copy;
                }
            }
            if (idx_va >= image_base &&
                idx_va - image_base + 4 <= image_size) {
                uint32_t zero = 0;  // exe TLS index 0
                memcpy(image + (idx_va - image_base), &zero, 4);
            }
            unsigned long ncb = 0;
            if (cb_va >= image_base &&
                cb_va - image_base < image_size) {
                for (uint64_t at = cb_va - image_base;
                     at + 8 <= image_size; at += 8) {
                    uint64_t cb = r64(image + at);
                    if (!cb) break;
                    ncb++;
                    if (recomp_call_guest_proc)
                        recomp_call_guest_proc(
                            cb + (uint64_t)g_image_delta,
                            (uint64_t)(uintptr_t)image, 1, 0, 0);
                    else
                        fprintf(stderr,
                                "checkpoint tls callback=0x%llx "
                                "NOT run (no bridge)\n",
                                (unsigned long long)cb);
                }
            }
            fprintf(stderr,
                    "checkpoint tls template=%u zero_fill=%u "
                    "index_va=0x%llx callbacks=%lu\n",
                    recomp_tls_template_size, recomp_tls_zero_fill,
                    (unsigned long long)idx_va, ncb);
        } else {
            fprintf(stderr, "checkpoint tls absent\n");
        }
    }
    fprintf(stderr,
            "checkpoint image_map=ok base=0x%llx delta=%lld size=%u "
            "imports=%d bound_shims=%d\n",
            (unsigned long long)(uintptr_t)image,
            (long long)g_image_delta, image_size, index, bound);
    fflush(stderr);
    return (uint64_t)(uintptr_t)image;
}

#ifdef __cplusplus
}
#endif
