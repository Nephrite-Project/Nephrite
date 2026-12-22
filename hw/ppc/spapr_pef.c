/*
 * The Protected Execution Facility under TCG: the Ultravisor
 *
 * A guest starts as any other, and asks for secure mode by an ultracall. The
 * Ultravisor then checks it against the ESM blob that its initrd brings, and
 * starts its kernel anew. This does what the Protected Execution Ultravisor
 * (https://github.com/open-power/ultravisor) and KVM do together, with the
 * blobs that svm-tool makes (https://github.com/open-power/svm-tools).
 *
 * The private key that blobs are made for is below, for anyone to know: a
 * guest that runs here shows that software can make and use them, and says
 * nothing about who can read it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "accel/tcg/confidential.h"
#include "crypto/aes-gcm.h"
#include "crypto/hash.h"
#include "crypto/rsa-oaep.h"
#include "exec/cputlb.h"
#include "exec/target_page.h"
#include "helper_regs.h"
#include "hw/ppc/spapr.h"
#include "hw/ppc/spapr_pef.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/ramblock.h"

#include <libfdt.h>

/* include/uapi_uvcall.h of the Ultravisor */
#define UV_WRITE_PATE           0xf104
#define UV_RESTRICTED_SPR_WRITE 0xf108
#define UV_RESTRICTED_SPR_READ  0xf10c
#define UV_ESM                  0xf110
#define UV_READ_SCOM            0xf114
#define UV_WRITE_SCOM           0xf118
#define UV_RETURN               0xf11c
#define UV_REGISTER_MEM_SLOT    0xf120
#define UV_UNREGISTER_MEM_SLOT  0xf124
#define UV_PAGE_IN              0xf128
#define UV_PAGE_OUT             0xf12c
#define UV_SHARE_PAGE           0xf130
#define UV_UNSHARE_PAGE         0xf134
#define UV_PAGE_INVAL           0xf138
#define UV_SVM_TERMINATE        0xf13c
#define UV_UNSHARE_ALL_PAGES    0xf140
#define UV_READ_MEM             0xf144
#define UV_WRITE_MEM            0xf148
#define UV_ESMB_GET_FILE        0xf14c
#define UV_SEND_SBE_COMMAND     0xf150

#define U_SUCCESS       0
#define U_FUNCTION      H_FUNCTION
#define U_PARAMETER     H_PARAMETER
#define U_PERMISSION    H_PERMISSION
#define U_P2            H_P2
#define U_P3            H_P3

/* The size of the pages that a guest shares. */
#define SVM_PAGE_BITS   16
#define SVM_PAGE_SIZE   (1ULL << SVM_PAGE_BITS)

#define SHA512_LEN      64
#define SYMKEY_LEN      32
/* No blob and no device tree comes near it. */
#define TREE_MAX        (16 * MiB)
#define FILE_NAME_LEN   64

/*
 * The wrapping key, whose public half scripts/ppc-emulated-wrapping-key.py
 * writes. Its public exponent is 65537.
 */
static const uint8_t wrap_modulus[RSA2048_BYTES] = {
    0xe9, 0xed, 0x38, 0xf0, 0x58, 0xc5, 0x58, 0x1e, 0xda, 0xe8, 0xe3, 0x69,
    0xfb, 0x05, 0x99, 0xbc, 0xac, 0x98, 0xa7, 0xf9, 0x37, 0xac, 0x01, 0x07,
    0xc1, 0x30, 0x16, 0xd7, 0x9e, 0x34, 0xca, 0x4b, 0x3b, 0x78, 0x8f, 0xbe,
    0xc6, 0x72, 0x07, 0x73, 0xf7, 0xf3, 0xff, 0x5e, 0x0e, 0x62, 0x7e, 0x1b,
    0xdd, 0xdf, 0xa4, 0x6a, 0xc8, 0x82, 0xc1, 0xf0, 0x2c, 0x19, 0xc5, 0xf2,
    0xac, 0xe3, 0xca, 0xca, 0x1c, 0x41, 0x56, 0x7b, 0xe0, 0x58, 0x70, 0x05,
    0x4f, 0xd3, 0xa0, 0xbc, 0xa2, 0xc5, 0xef, 0x2e, 0xc7, 0x18, 0x0a, 0x25,
    0xb4, 0xce, 0x8f, 0x5d, 0x63, 0xf5, 0xaf, 0x92, 0x49, 0x72, 0x9e, 0xab,
    0xe6, 0x06, 0x4d, 0xec, 0xf3, 0x2a, 0x8d, 0x7a, 0xbc, 0x92, 0x21, 0x4c,
    0x9f, 0xa1, 0x2c, 0xd4, 0x1d, 0x3d, 0xdd, 0xab, 0x9e, 0x02, 0x8a, 0x0b,
    0x5e, 0x3e, 0x02, 0x73, 0x29, 0xb1, 0xa2, 0x28, 0x70, 0x34, 0x6e, 0x3f,
    0xc7, 0x3f, 0x09, 0xc1, 0x1f, 0x8d, 0x30, 0x0a, 0x29, 0xbe, 0xce, 0xdb,
    0x4e, 0x6b, 0x7d, 0xfe, 0xf0, 0x36, 0x23, 0x11, 0x19, 0xd4, 0xab, 0x72,
    0x02, 0x1d, 0x14, 0x29, 0x6f, 0xa2, 0xd2, 0x10, 0x4e, 0x61, 0xc9, 0x9f,
    0x83, 0xe7, 0xfa, 0x2b, 0xb4, 0xb6, 0x3f, 0x16, 0x35, 0xf0, 0x43, 0x76,
    0x45, 0x0e, 0x13, 0x6b, 0xd4, 0x1e, 0x76, 0x1f, 0xb9, 0xbb, 0xe4, 0x77,
    0xa6, 0x7a, 0xb5, 0x5b, 0xf8, 0xa4, 0xc9, 0x17, 0x85, 0x94, 0x23, 0x9c,
    0x0a, 0x0f, 0x6a, 0x4e, 0x98, 0x57, 0x87, 0x47, 0x5e, 0x98, 0xff, 0x31,
    0x9f, 0x49, 0x3c, 0xb3, 0xf3, 0x2a, 0xd0, 0x2b, 0xd2, 0xf2, 0xc4, 0x7b,
    0x88, 0xe3, 0x19, 0x20, 0x62, 0x94, 0x8a, 0x68, 0xd7, 0x9a, 0x6e, 0x1c,
    0x11, 0x4b, 0xe5, 0x50, 0xfe, 0x52, 0xb5, 0xcc, 0xbb, 0xdb, 0x91, 0x0d,
    0xeb, 0x47, 0x34, 0xf7,
};

static const uint8_t wrap_private_exponent[RSA2048_BYTES] = {
    0x6c, 0x60, 0x8e, 0x7f, 0xb3, 0xf1, 0x02, 0x29, 0x91, 0x6c, 0x52, 0x68,
    0x38, 0x77, 0x58, 0xc9, 0xb4, 0x01, 0x29, 0xd9, 0x69, 0xb4, 0x93, 0xe9,
    0x9e, 0xd4, 0x83, 0xd0, 0xb3, 0xa8, 0x6b, 0x8c, 0xbd, 0x69, 0xd6, 0xd7,
    0x21, 0x23, 0x95, 0x56, 0x62, 0x2b, 0x36, 0x45, 0xc2, 0x4e, 0x59, 0x74,
    0xd9, 0xaf, 0x92, 0x82, 0x32, 0x91, 0x79, 0xfe, 0xa6, 0xbf, 0xee, 0x18,
    0xc7, 0x86, 0xe5, 0xde, 0x0b, 0x87, 0x2d, 0xe5, 0x48, 0x84, 0x50, 0xa9,
    0xf5, 0x58, 0xeb, 0xe0, 0x59, 0x5d, 0x70, 0xb9, 0xf0, 0x5d, 0xaf, 0xdd,
    0xd6, 0x4d, 0xd8, 0xd8, 0x00, 0xc6, 0xc3, 0xe7, 0xf7, 0x85, 0x56, 0x03,
    0xf8, 0x17, 0x35, 0xa5, 0x30, 0xe7, 0xa7, 0x12, 0x95, 0x28, 0xf2, 0xaa,
    0x88, 0x4e, 0x68, 0xf1, 0x80, 0xf6, 0xb7, 0xab, 0x9a, 0x12, 0x3d, 0x18,
    0x95, 0x3a, 0x0f, 0x72, 0x81, 0x7f, 0x9d, 0xcb, 0x51, 0x8b, 0xa3, 0x50,
    0xd3, 0x2a, 0x58, 0x65, 0x9b, 0x86, 0xbf, 0x6e, 0xa0, 0xa3, 0xcb, 0x68,
    0x12, 0x21, 0x2e, 0x5f, 0x97, 0x48, 0xf1, 0x8b, 0x9d, 0x31, 0x8e, 0xfa,
    0x42, 0xc5, 0x14, 0xce, 0xe9, 0x36, 0x2b, 0x58, 0x70, 0xb6, 0x36, 0x4b,
    0x27, 0x33, 0x62, 0xf8, 0x1d, 0x1f, 0xe0, 0xa8, 0xba, 0x0a, 0xa5, 0x0e,
    0x1f, 0x6c, 0xbe, 0x45, 0x20, 0x64, 0xb2, 0x00, 0xd0, 0xc1, 0x5c, 0x8b,
    0xaa, 0xb6, 0x70, 0x93, 0x10, 0xdf, 0x5d, 0xdf, 0x32, 0xd2, 0xa9, 0x0d,
    0xc0, 0x68, 0xa3, 0x3e, 0x69, 0x4e, 0x3e, 0xa7, 0x89, 0x82, 0xf1, 0xe3,
    0x35, 0x55, 0x02, 0xff, 0x30, 0x04, 0x19, 0x56, 0xb6, 0x46, 0x80, 0xa4,
    0x3d, 0x76, 0x14, 0x4b, 0xfe, 0xd4, 0x0d, 0x6d, 0x8a, 0x24, 0xd8, 0x96,
    0xae, 0xb6, 0x27, 0x8d, 0x7b, 0x5d, 0x03, 0xdb, 0x01, 0xa0, 0x84, 0xc3,
    0x4f, 0xc9, 0x9e, 0xc1,
};

/* A file of the blob, which one process reads once, in order. */
typedef struct PefFile {
    target_ulong pid;
    uint64_t read;
} PefFile;

static struct {
    MemoryRegion *ram;
    uint64_t size;
    bool secure;

    uint8_t symkey[SYMKEY_LEN];
    /* The tree with the attached files, encrypted, or NULL. */
    void *files_tree;
    GHashTable *files;
} pef;

/* Where in memory something of the guest's is. */
typedef struct PefRange {
    uint64_t start;
    uint64_t len;
} PefRange;

bool spapr_pef_secure(void)
{
    return pef.secure;
}

static bool pef_read(uint64_t addr, void *buf, size_t len)
{
    return addr <= pef.size && len <= pef.size - addr &&
           !address_space_read(&address_space_memory, addr,
                               MEMTXATTRS_UNSPECIFIED, buf, len);
}

/* The device tree at ADDR, or NULL. */
static void *pef_read_tree(uint64_t addr, uint64_t max)
{
    g_autofree void *fdt = NULL;
    struct fdt_header header;
    uint32_t size;

    if (!pef_read(addr, &header, sizeof(header)) ||
        fdt_magic(&header) != FDT_MAGIC) {
        return NULL;
    }
    size = fdt_totalsize(&header);
    if (size < sizeof(header) || size > MIN(max, TREE_MAX)) {
        return NULL;
    }
    fdt = g_malloc(size);
    if (!pef_read(addr, fdt, size) || fdt_check_full(fdt, size)) {
        return NULL;
    }
    return g_steal_pointer(&fdt);
}

static const void *pef_prop(const void *fdt, const char *path,
                            const char *name, int *len)
{
    int node = fdt_path_offset(fdt, path);

    return node < 0 ? NULL : fdt_getprop(fdt, node, name, len);
}

/* A number of one or two cells. */
static bool pef_prop_number(const void *fdt, const char *path,
                            const char *name, uint64_t *value)
{
    int len;
    const void *prop = pef_prop(fdt, path, name, &len);

    if (!prop || (len != 4 && len != 8)) {
        return false;
    }
    *value = len == 8 ? ldq_be_p(prop) : ldl_be_p(prop);
    return true;
}

static bool pef_prop_range(const void *fdt, const char *start,
                           const char *end, PefRange *r)
{
    uint64_t last;

    if (!pef_prop_number(fdt, "/chosen", start, &r->start) ||
        !pef_prop_number(fdt, "/chosen", end, &last) || last < r->start ||
        last > pef.size) {
        return false;
    }
    r->len = last - r->start;
    return true;
}

static uint32_t cpio_number(const char field[8])
{
    uint32_t number = 0;

    for (int i = 0; i < 8; i++) {
        number = number << 4 | (g_ascii_xdigit_value(field[i]) & 0xf);
    }
    return number;
}

/*
 * The blob is a file below opt/ibm/pef of a cpio archive of its own, before
 * the initrd proper: INITRD becomes the latter.
 */
static void *pef_initrd_blob(PefRange *initrd)
{
    static const char path[] = "opt/ibm/pef";
    struct {
        char magic[6];
        char fields[13][8];
    } header;
    enum { FILE_SIZE = 6, NAME_SIZE = 11 };
    uint64_t start = QEMU_ALIGN_UP(initrd->start, 4), at = start;
    uint64_t end = initrd->start + initrd->len;
    void *blob = NULL;

    while (at < end && pef_read(at, &header, sizeof(header)) &&
           !memcmp(header.magic, "070701", sizeof(header.magic))) {
        uint32_t name_size = cpio_number(header.fields[NAME_SIZE]);
        uint32_t file_size = cpio_number(header.fields[FILE_SIZE]);
        uint64_t name = at + sizeof(header);
        uint64_t data = QEMU_ALIGN_UP(name + name_size, 4);
        char text[sizeof(path)] = { 0 };

        if (!pef_read(name, text, MIN(name_size, sizeof(path) - 1))) {
            break;
        }
        at = QEMU_ALIGN_UP(data + file_size, 4);
        if (name_size == sizeof("TRAILER!!!") && g_str_has_prefix(text,
                                                                  "TRAILER")) {
            at = start + QEMU_ALIGN_UP(at - start, 512);
            if (blob && at <= end) {
                initrd->len -= at - initrd->start;
                initrd->start = at;
                return blob;
            }
            break;
        }
        if (!file_size || blob) {
            continue;
        }
        if (strcmp(text, path)) {
            break;
        }
        for (uint32_t i = 0; i + sizeof(uint32_t) <= file_size && !blob;
             i += sizeof(uint32_t)) {
            blob = pef_read_tree(data + i, file_size - i);
        }
    }
    g_free(blob);
    return NULL;
}

/*
 * The file that NODE of a blob's trees has, decrypted: its iv, its mac, and
 * its ciphertext by AES-256-GCM.
 */
static uint8_t *pef_decrypt_file(const void *fdt, const char *node, int *len)
{
    int iv_len, mac_len;
    const uint8_t *iv = pef_prop(fdt, node, "iv", &iv_len);
    const uint8_t *mac = pef_prop(fdt, node, "mac", &mac_len);
    const uint8_t *in = pef_prop(fdt, node, "ciphertext", len);
    g_autofree uint8_t *out = NULL;
    uint8_t tag[AES_GCM_TAG];

    if (!iv || !iv_len || !mac || mac_len != sizeof(tag) || !in) {
        return NULL;
    }
    out = g_memdup2(in, *len);
    aes256_gcm(pef.symkey, iv, iv_len, NULL, 0, out, *len, false, tag);
    if (memcmp(tag, mac, sizeof(tag))) {
        return NULL;
    }
    return g_steal_pointer(&out);
}

static void sha512(const void *data, size_t len, uint8_t digest[SHA512_LEN])
{
    size_t size = SHA512_LEN;

    qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA512, data, len, &digest, &size,
                       &error_abort);
}

static bool pef_digest_is(const void *digests, const char *name,
                          const void *data, size_t len)
{
    int prop_len;
    const void *want = pef_prop(digests, "/digests", name, &prop_len);
    uint8_t digest[SHA512_LEN];

    if (!want || prop_len != sizeof(digest)) {
        return false;
    }
    sha512(data, len, digest);
    return !memcmp(digest, want, sizeof(digest));
}

static bool pef_memory_is(const void *digests, const char *name,
                          const PefRange *r)
{
    g_autofree void *data = NULL;

    if (r->start > pef.size || r->len > pef.size - r->start) {
        return false;
    }
    data = g_malloc(r->len);
    return pef_read(r->start, data, r->len) &&
           pef_digest_is(digests, name, data, r->len);
}

/*
 * Checks the guest whose kernel is at KBASE and whose device tree is FDT:
 * returns what is wrong with it, or NULL.
 */
static const char *pef_check(uint64_t kbase, const void *fdt)
{
    PefRange initrd, blob_range, rtas, kernel = { .start = kbase };
    g_autofree void *blob = NULL;
    g_autofree uint8_t *digests = NULL;
    const void *prop, *bootargs;
    size_t key_len;
    uint8_t key[RSA2048_OAEP_MAX];
    int len, bootargs_len;

    if (!pef_prop_number(fdt, "/rtas", "linux,rtas-base", &rtas.start) ||
        !pef_prop_number(fdt, "/rtas", "slof,rtas-size", &rtas.len)) {
        return "its device tree has no RTAS";
    }
    if (!pef_prop_range(fdt, "linux,initrd-start", "linux,initrd-end",
                        &initrd)) {
        return "it has no initrd";
    }
    bootargs = pef_prop(fdt, "/chosen", "bootargs", &bootargs_len);
    if (!bootargs || !bootargs_len) {
        return "it has no command line";
    }

    if (pef_prop_range(fdt, "linux,esm-blob-start", "linux,esm-blob-end",
                       &blob_range)) {
        blob = pef_read_tree(blob_range.start, blob_range.len);
    } else {
        blob = pef_initrd_blob(&initrd);
    }
    if (!blob) {
        return "it has no ESM blob";
    }
    prop = pef_prop(blob, "/lockboxes/lockbox-1", "encrypted-symkey", &len);
    if (!prop || len != RSA2048_BYTES ||
        !rsa2048_oaep_decrypt(wrap_modulus, wrap_private_exponent, prop, key,
                              &key_len) || key_len != sizeof(pef.symkey)) {
        return "its ESM blob is not authorized for this machine";
    }
    memcpy(pef.symkey, key, sizeof(pef.symkey));

    digests = pef_decrypt_file(blob, "/digest/digests-fdt", &len);
    if (!digests || fdt_check_full(digests, len)) {
        return "its ESM blob has no valid digests";
    }
    if (!pef_memory_is(digests, "rtas", &rtas)) {
        return "its RTAS differs from the ESM blob's";
    }
    if (!pef_prop_number(digests, "/digests", "kernel-size", &kernel.len) ||
        !pef_memory_is(digests, "kernel", &kernel)) {
        return "its kernel differs from the ESM blob's";
    }
    if (!pef_memory_is(digests, "initrd", &initrd)) {
        return "its initrd differs from the ESM blob's";
    }
    if (!pef_digest_is(digests, "bootargs", bootargs, bootargs_len - 1)) {
        return "its command line differs from the ESM blob's";
    }

    /* Attached files are optional. */
    prop = pef_prop(blob, "/file", "files-fdt", &len);
    if (prop && !fdt_check_full(prop, len)) {
        pef.files_tree = g_memdup2(prop, len);
    }
    return NULL;
}

/*
 * The guest becomes a secure one: it goes on at its kernel, with what a boot
 * loader would pass, and does not return from the call.
 */
static target_long pef_enter(PowerPCCPU *cpu)
{
    CPUPPCState *env = &cpu->env;
    uint64_t kbase = env->gpr[4], tree = env->gpr[5];
    SpaprMachineState *spapr = SPAPR_MACHINE(qdev_get_machine());
    g_autofree void *fdt = NULL;
    const char *wrong;
    CPUState *cs;

    if (pef.secure) {
        return U_SUCCESS;
    }
    if (!kbase) {
        return U_P2;
    }
    if (!tree) {
        return U_P3;
    }
    fdt = pef_read_tree(tree, TREE_MAX);
    if (!fdt) {
        wrong = "it has no valid device tree";
    } else if (!spapr_ovec_test(spapr->ov5_cas, OV5_MMU_RADIX_300)) {
        wrong = "it does not use the radix MMU";
    } else {
        wrong = pef_check(kbase, fdt);
    }
    if (wrong) {
        error_report("The Ultravisor does not make the guest a secure one: %s",
                     wrong);
        /* What H_SVM_INIT_ABORT has the guest find. */
        return H_PARAMETER;
    }

    pef.files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    tcg_exported_ram_reset();
    ram_block_guard_set(pef.ram->ram_block, 0, pef.size, true);
    pef.secure = true;
    CPU_FOREACH(cs) {
        tlb_flush(cs);
    }

    env->msr |= R_MSR_S_MASK;
    env->msr &= ~R_MSR_EE_MASK;
    hreg_compute_hflags(env);
    env->nip = kbase;
    env->gpr[4] = kbase;
    env->gpr[5] = 0;
    return tree;
}

static target_long pef_share(uint64_t gfn, uint64_t count, bool share)
{
    uint64_t pages = pef.size >> SVM_PAGE_BITS;

    if (gfn >= pages) {
        return U_PARAMETER;
    }
    if (count > pages - gfn) {
        return U_P2;
    }
    ram_block_guard_set(pef.ram->ram_block, gfn << SVM_PAGE_BITS,
                        count << SVM_PAGE_BITS, !share);
    address_space_set(&address_space_memory, gfn << SVM_PAGE_BITS, 0,
                      count << SVM_PAGE_BITS,
                      (MemTxAttrs) { .confidential = 1 });
    return U_SUCCESS;
}

static target_long pef_unshare_all(void)
{
    for (uint64_t gfn = 0; gfn < pef.size >> SVM_PAGE_BITS; gfn++) {
        if (!ram_block_guard_get(pef.ram->ram_block, gfn << SVM_PAGE_BITS)) {
            pef_share(gfn, 1, false);
        }
    }
    return U_SUCCESS;
}

/*
 * Up to 64 bytes of the file that is attached to the blob with the name in
 * R5 to R12, from the offset in R4 on: they go to R4 to R11.
 */
static target_long pef_get_file(CPUPPCState *env)
{
    g_autofree char *name = g_malloc0(FILE_NAME_LEN + 1), *node = NULL;
    g_autofree uint8_t *data = NULL;
    uint64_t offset = env->gpr[4];
    uint8_t part[8 * 8] = { 0 };
    PefFile *file;
    int len;

    if (!pef.secure || !pef.files_tree) {
        return U_PARAMETER;
    }
    for (int i = 0; i < FILE_NAME_LEN / 8; i++) {
        stq_be_p(name + 8 * i, env->gpr[5 + i]);
    }
    node = g_strconcat("/files/", name, NULL);
    data = pef_decrypt_file(pef.files_tree, node, &len);
    if (!data) {
        return U_PARAMETER;
    }

    file = g_hash_table_lookup(pef.files, name);
    if (!file) {
        file = g_new0(PefFile, 1);
        file->pid = env->spr[SPR_BOOKS_PID];
        g_hash_table_insert(pef.files, g_steal_pointer(&name), file);
    }
    if (file->pid != env->spr[SPR_BOOKS_PID] || offset < file->read) {
        return U_PARAMETER;
    }
    if (offset >= len) {
        return 0;
    }
    len = MIN(len - offset, sizeof(part));
    memcpy(part, data + offset, len);
    for (int i = 0; i < sizeof(part) / 8; i++) {
        env->gpr[4 + i] = ldq_be_p(part + 8 * i);
    }
    file->read = offset + len;
    return len;
}

bool spapr_pef_ultracall(PPCVirtualHypervisor *vhyp, PowerPCCPU *cpu)
{
    CPUPPCState *env = &cpu->env;
    uint64_t function = env->gpr[3];
    target_long ret = U_FUNCTION;

    if (!pef.ram) {
        return false;
    }
    switch (function) {
    case UV_WRITE_PATE:
    case UV_RESTRICTED_SPR_WRITE:
    case UV_RESTRICTED_SPR_READ:
    case UV_READ_SCOM:
    case UV_WRITE_SCOM:
    case UV_RETURN:
    case UV_REGISTER_MEM_SLOT:
    case UV_UNREGISTER_MEM_SLOT:
    case UV_PAGE_IN:
    case UV_PAGE_OUT:
    case UV_PAGE_INVAL:
    case UV_SVM_TERMINATE:
    case UV_READ_MEM:
    case UV_WRITE_MEM:
    case UV_SEND_SBE_COMMAND:
        /* These are the hypervisor's. */
        ret = U_PERMISSION;
        break;
    case UV_SHARE_PAGE:
    case UV_UNSHARE_PAGE:
    case UV_UNSHARE_ALL_PAGES:
        if (!pef.secure) {
            ret = U_PERMISSION;
            break;
        }
        /* fall through */
    case UV_ESM:
        if (FIELD_EX64(env->msr, MSR, PR)) {
            ret = U_PERMISSION;
        } else if (function == UV_ESM) {
            ret = pef_enter(cpu);
        } else if (function == UV_UNSHARE_ALL_PAGES) {
            ret = pef_unshare_all();
        } else {
            ret = pef_share(env->gpr[4], env->gpr[5],
                            function == UV_SHARE_PAGE);
        }
        break;
    case UV_ESMB_GET_FILE:
        ret = pef_get_file(env);
        break;
    default:
        break;
    }
    env->gpr[3] = ret;
    return true;
}

void spapr_pef_reset(void)
{
    if (!pef.secure) {
        return;
    }
    pef.secure = false;
    ram_block_guard_set(pef.ram->ram_block, 0, pef.size, false);
    tcg_clear_ram(pef.ram, NULL, true);
    g_clear_pointer(&pef.files_tree, g_free);
    g_clear_pointer(&pef.files, g_hash_table_destroy);
    memset(pef.symkey, 0, sizeof(pef.symkey));
}

void spapr_pef_init(void)
{
    pef.ram = MACHINE(qdev_get_machine())->ram;
    pef.size = memory_region_size(pef.ram);
    tcg_exported_ram_init(pef.ram->ram_block, 0);
}
