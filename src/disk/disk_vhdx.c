/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_vhdx.c - see disk_vhdx.h. */
#include "disk/disk_vhdx.h"
#include "disk/utf16_path.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ little helpers */
static const uint32_t vx_crc_tab[256] = {
    0x00000000u, 0xF26B8303u, 0xE13B70F7u, 0x1350F3F4u, 0xC79A971Fu, 0x35F1141Cu, 0x26A1E7E8u, 0xD4CA64EBu,
    0x8AD958CFu, 0x78B2DBCCu, 0x6BE22838u, 0x9989AB3Bu, 0x4D43CFD0u, 0xBF284CD3u, 0xAC78BF27u, 0x5E133C24u,
    0x105EC76Fu, 0xE235446Cu, 0xF165B798u, 0x030E349Bu, 0xD7C45070u, 0x25AFD373u, 0x36FF2087u, 0xC494A384u,
    0x9A879FA0u, 0x68EC1CA3u, 0x7BBCEF57u, 0x89D76C54u, 0x5D1D08BFu, 0xAF768BBCu, 0xBC267848u, 0x4E4DFB4Bu,
    0x20BD8EDEu, 0xD2D60DDDu, 0xC186FE29u, 0x33ED7D2Au, 0xE72719C1u, 0x154C9AC2u, 0x061C6936u, 0xF477EA35u,
    0xAA64D611u, 0x580F5512u, 0x4B5FA6E6u, 0xB93425E5u, 0x6DFE410Eu, 0x9F95C20Du, 0x8CC531F9u, 0x7EAEB2FAu,
    0x30E349B1u, 0xC288CAB2u, 0xD1D83946u, 0x23B3BA45u, 0xF779DEAEu, 0x05125DADu, 0x1642AE59u, 0xE4292D5Au,
    0xBA3A117Eu, 0x4851927Du, 0x5B016189u, 0xA96AE28Au, 0x7DA08661u, 0x8FCB0562u, 0x9C9BF696u, 0x6EF07595u,
    0x417B1DBCu, 0xB3109EBFu, 0xA0406D4Bu, 0x522BEE48u, 0x86E18AA3u, 0x748A09A0u, 0x67DAFA54u, 0x95B17957u,
    0xCBA24573u, 0x39C9C670u, 0x2A993584u, 0xD8F2B687u, 0x0C38D26Cu, 0xFE53516Fu, 0xED03A29Bu, 0x1F682198u,
    0x5125DAD3u, 0xA34E59D0u, 0xB01EAA24u, 0x42752927u, 0x96BF4DCCu, 0x64D4CECFu, 0x77843D3Bu, 0x85EFBE38u,
    0xDBFC821Cu, 0x2997011Fu, 0x3AC7F2EBu, 0xC8AC71E8u, 0x1C661503u, 0xEE0D9600u, 0xFD5D65F4u, 0x0F36E6F7u,
    0x61C69362u, 0x93AD1061u, 0x80FDE395u, 0x72966096u, 0xA65C047Du, 0x5437877Eu, 0x4767748Au, 0xB50CF789u,
    0xEB1FCBADu, 0x197448AEu, 0x0A24BB5Au, 0xF84F3859u, 0x2C855CB2u, 0xDEEEDFB1u, 0xCDBE2C45u, 0x3FD5AF46u,
    0x7198540Du, 0x83F3D70Eu, 0x90A324FAu, 0x62C8A7F9u, 0xB602C312u, 0x44694011u, 0x5739B3E5u, 0xA55230E6u,
    0xFB410CC2u, 0x092A8FC1u, 0x1A7A7C35u, 0xE811FF36u, 0x3CDB9BDDu, 0xCEB018DEu, 0xDDE0EB2Au, 0x2F8B6829u,
    0x82F63B78u, 0x709DB87Bu, 0x63CD4B8Fu, 0x91A6C88Cu, 0x456CAC67u, 0xB7072F64u, 0xA457DC90u, 0x563C5F93u,
    0x082F63B7u, 0xFA44E0B4u, 0xE9141340u, 0x1B7F9043u, 0xCFB5F4A8u, 0x3DDE77ABu, 0x2E8E845Fu, 0xDCE5075Cu,
    0x92A8FC17u, 0x60C37F14u, 0x73938CE0u, 0x81F80FE3u, 0x55326B08u, 0xA759E80Bu, 0xB4091BFFu, 0x466298FCu,
    0x1871A4D8u, 0xEA1A27DBu, 0xF94AD42Fu, 0x0B21572Cu, 0xDFEB33C7u, 0x2D80B0C4u, 0x3ED04330u, 0xCCBBC033u,
    0xA24BB5A6u, 0x502036A5u, 0x4370C551u, 0xB11B4652u, 0x65D122B9u, 0x97BAA1BAu, 0x84EA524Eu, 0x7681D14Du,
    0x2892ED69u, 0xDAF96E6Au, 0xC9A99D9Eu, 0x3BC21E9Du, 0xEF087A76u, 0x1D63F975u, 0x0E330A81u, 0xFC588982u,
    0xB21572C9u, 0x407EF1CAu, 0x532E023Eu, 0xA145813Du, 0x758FE5D6u, 0x87E466D5u, 0x94B49521u, 0x66DF1622u,
    0x38CC2A06u, 0xCAA7A905u, 0xD9F75AF1u, 0x2B9CD9F2u, 0xFF56BD19u, 0x0D3D3E1Au, 0x1E6DCDEEu, 0xEC064EEDu,
    0xC38D26C4u, 0x31E6A5C7u, 0x22B65633u, 0xD0DDD530u, 0x0417B1DBu, 0xF67C32D8u, 0xE52CC12Cu, 0x1747422Fu,
    0x49547E0Bu, 0xBB3FFD08u, 0xA86F0EFCu, 0x5A048DFFu, 0x8ECEE914u, 0x7CA56A17u, 0x6FF599E3u, 0x9D9E1AE0u,
    0xD3D3E1ABu, 0x21B862A8u, 0x32E8915Cu, 0xC083125Fu, 0x144976B4u, 0xE622F5B7u, 0xF5720643u, 0x07198540u,
    0x590AB964u, 0xAB613A67u, 0xB831C993u, 0x4A5A4A90u, 0x9E902E7Bu, 0x6CFBAD78u, 0x7FAB5E8Cu, 0x8DC0DD8Fu,
    0xE330A81Au, 0x115B2B19u, 0x020BD8EDu, 0xF0605BEEu, 0x24AA3F05u, 0xD6C1BC06u, 0xC5914FF2u, 0x37FACCF1u,
    0x69E9F0D5u, 0x9B8273D6u, 0x88D28022u, 0x7AB90321u, 0xAE7367CAu, 0x5C18E4C9u, 0x4F48173Du, 0xBD23943Eu,
    0xF36E6F75u, 0x0105EC76u, 0x12551F82u, 0xE03E9C81u, 0x34F4F86Au, 0xC69F7B69u, 0xD5CF889Du, 0x27A40B9Eu,
    0x79B737BAu, 0x8BDCB4B9u, 0x988C474Du, 0x6AE7C44Eu, 0xBE2DA0A5u, 0x4C4623A6u, 0x5F16D052u, 0xAD7D5351u,
};

uint32_t vhdx_crc32c(uint32_t crc, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t c = ~crc;
    for (size_t i = 0; i < n; i++) c = vx_crc_tab[(c ^ b[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}
/* the CRC of n bytes with the 4-byte checksum field at at counted as zero */
static uint32_t vx_crc_skip(const uint8_t *p, size_t n, size_t at)
{
    static const uint8_t z[4];
    uint32_t c = vhdx_crc32c(0, p, at);
    c = vhdx_crc32c(c, z, 4);
    return vhdx_crc32c(c, p + at + 4, n - at - 4);
}

static uint16_t vx_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t vx_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t vx_le64(const uint8_t *p) { return (uint64_t)vx_le32(p) | (uint64_t)vx_le32(p + 4) << 32; }
static void vx_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void vx_put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void vx_put64(uint8_t *p, uint64_t v) { vx_put32(p, (uint32_t)v); vx_put32(p + 4, (uint32_t)(v >> 32)); }
static int vx_zero16(const uint8_t *g) { for (int i = 0; i < 16; i++) if (g[i]) return 0; return 1; }

/* A GUID as Windows stores it: the first three fields little-endian. */
#define VX_GUID(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
    { (uint8_t)(a), (uint8_t)((a) >> 8), (uint8_t)((a) >> 16), (uint8_t)((uint32_t)(a) >> 24), \
      (uint8_t)(b), (uint8_t)((b) >> 8), (uint8_t)(c), (uint8_t)((c) >> 8), d0, d1, d2, d3, d4, d5, d6, d7 }
static const uint8_t vx_g_bat[16]    = VX_GUID(0x2DC27766, 0xF623, 0x4200, 0x9D, 0x64, 0x11, 0x5E, 0x9B, 0xFD, 0x4A, 0x08);
static const uint8_t vx_g_meta[16]   = VX_GUID(0x8B7CA206, 0x4790, 0x4B9A, 0xB8, 0xFE, 0x57, 0x5F, 0x05, 0x0F, 0x88, 0x6E);
static const uint8_t vx_g_fparam[16] = VX_GUID(0xCAA16737, 0xFA36, 0x4D43, 0xB3, 0xB6, 0x33, 0xF0, 0xAA, 0x44, 0xE7, 0x6B);
static const uint8_t vx_g_vsize[16]  = VX_GUID(0x2FA54224, 0xCD1B, 0x4876, 0xB2, 0x11, 0x5D, 0xBE, 0xD8, 0x3B, 0xF4, 0xB8);
static const uint8_t vx_g_page83[16] = VX_GUID(0xBECA12AB, 0xB2E6, 0x4523, 0x93, 0xEF, 0xC3, 0x09, 0xE0, 0x00, 0xC7, 0x46);
static const uint8_t vx_g_lss[16]    = VX_GUID(0x8141BF1D, 0xA96F, 0x4709, 0xBA, 0x47, 0xF2, 0x33, 0xA8, 0xFA, 0xAB, 0x5F);
static const uint8_t vx_g_pss[16]    = VX_GUID(0xCDA348C7, 0x445D, 0x4471, 0x9C, 0xC9, 0xE9, 0x88, 0x52, 0x51, 0xC5, 0x56);
static const uint8_t vx_g_parent[16] = VX_GUID(0xA8D35F2D, 0xB30B, 0x454D, 0xAB, 0xF7, 0xD3, 0xD8, 0x48, 0x34, 0xAB, 0x0C);

/* where the fixed structures are */
#define VX_HDR1   (64u << 10)
#define VX_HDR2   (128u << 10)
#define VX_RT1    (192u << 10)
#define VX_RT2    (256u << 10)
#define VX_RT_LEN (64u << 10)
#define VX_SECTOR 4096u
#define VX_META_TABLE (64u << 10)   /* the metadata table's size at the region's start */

/* BAT entry states */
enum { VX_NOT_PRESENT = 0, VX_UNDEFINED = 1, VX_ZERO = 2, VX_UNMAPPED = 3, VX_UNMAPPED_OLD = 5,
       VX_FULL = 6, VX_PARTIAL = 7 };
#define VX_SB_PRESENT 6
#define VX_OFF_MASK (~(uint64_t)0xFFFFF)

struct Vhdx {
    VhdxIo io;
    int rw;
    uint64_t fsize;                 /* the file's size as written so far */
    uint8_t hdr[VX_SECTOR];         /* the current header */
    int hslot;                      /* 0: header 1 is current, 1: header 2 */
    uint64_t hseq;
    uint64_t log_off, bat_off, meta_off;
    uint32_t log_len, bat_len, meta_len;
    uint64_t size;
    uint32_t block, lss, pss, chunk, nbat, nblocks;
    uint32_t vsize_off;             /* the disk size item, in the metadata region */
    int fixed;                      /* the file parameters' LeaveBlocksAllocated */
    int has_parent;
    unsigned flags;                 /* vhdx_open()'s */
    uint8_t page83[16];
    VhdxParent par;                 /* has_parent: the locator, parsed */
    uint32_t par_off, par_len, par_ent;   /* its item: offset in the metadata region, bytes, table entry */
    VhdxParentRead prd;             /* where a differencing disk reads what it does not hold */
    void *pctx;
    uint8_t *bat;                   /* the BAT as in the file (little-endian), whole 4 KB pages */
    size_t bat_bytes;
    int session;                    /* the headers name this session's log; GUIDs changed */
    uint8_t log_guid[16];
    uint64_t log_seq;
    uint32_t log_pos;
    /* a log entry that is on the drive and could not be applied or made
     * invalid (the host failed): taken back before the next change */
    struct { uint32_t n; uint64_t ent, at[32]; uint8_t *was; } undo;
    int replayed;
    /* read-only with a log to replay: the replay kept in memory, laid over
     * the file's bytes (rio: the file itself) */
    struct VxOv { uint64_t off, len; uint8_t *data; } *ov;   /* data NULL: zeros */
    uint32_t nov, ovcap;
    VhdxIo rio;
    char err[200];
};

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 2, 3)))   /* %llu, as MinGW's vsnprintf() takes it */
#elif defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static int vx_fail(Vhdx *v, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(v->err, sizeof v->err, fmt, a);
    va_end(a);
    return 0;
}

int vhdx_probe(const uint8_t *p, size_t n)
{
    return n >= 8 && !memcmp(p, "vhdxfile", 8);
}

/* [a, a + al) and [b, b + bl) overlap (no sum can wrap: callers bound both to VHDX_FILE_MAX) */
static int vx_overlap(uint64_t a, uint64_t al, uint64_t b, uint64_t bl)
{
    return a < b + bl && b < a + al;
}
/* a range the structures of the file hold: the first MB, the log, the BAT, the metadata */
static int vx_in_structs(const Vhdx *v, uint64_t off, uint64_t len)
{
    return vx_overlap(off, len, 0, VHDX_MB) || vx_overlap(off, len, v->log_off, v->log_len) ||
           vx_overlap(off, len, v->bat_off, v->bat_len) || vx_overlap(off, len, v->meta_off, v->meta_len);
}

/* ------------------------------------------------------------ headers */
static int vx_hdr_valid(const uint8_t *h)
{
    return !memcmp(h, "head", 4) && vx_le32(h + 4) == vx_crc_skip(h, VX_SECTOR, 4);
}
static int vx_headers(Vhdx *v)
{
    uint8_t h[2][VX_SECTOR];
    int ok[2];
    for (int i = 0; i < 2; i++)
        ok[i] = v->io.pread(v->io.ctx, i ? VX_HDR2 : VX_HDR1, h[i], VX_SECTOR) && vx_hdr_valid(h[i]);
    if (!ok[0] && !ok[1]) return vx_fail(v, "neither of its two headers is valid (signature or CRC-32C)");
    int cur = !ok[0] ? 1 : !ok[1] ? 0 : vx_le64(h[1] + 8) > vx_le64(h[0] + 8);
    const uint8_t *c = h[cur];
    memcpy(v->hdr, c, VX_SECTOR);
    v->hslot = cur;
    v->hseq = vx_le64(c + 8);
    uint16_t logver = vx_le16(c + 64), ver = vx_le16(c + 66);
    uint32_t loglen = vx_le32(c + 68);
    uint64_t logoff = vx_le64(c + 72);
    if (ver != 1 || logver != 0) return vx_fail(v, "format version %u, log version %u (vslop reads version 1, log version 0)", ver, logver);
    if (loglen < VHDX_MB || loglen % VHDX_MB || loglen > VHDX_LOG_MAX)
        return vx_fail(v, "a log of %u bytes (1 MB steps, at most %u MB)", loglen, VHDX_LOG_MAX >> 20);
    if (logoff < VHDX_MB || logoff % VHDX_MB || logoff > VHDX_FILE_MAX || logoff + loglen > v->fsize)
        return vx_fail(v, "its log lies outside the file");
    v->log_off = logoff;
    v->log_len = loglen;
    return 1;
}
/* The header written to the other slot with the next sequence number,
 * flushed: it is then the current one. guids NULL = kept. */
static int vx_hdr_put(Vhdx *v, const uint8_t *file_guid, const uint8_t *data_guid, const uint8_t log_guid[16])
{
    uint8_t h[VX_SECTOR];
    memcpy(h, v->hdr, VX_SECTOR);
    uint64_t seq = v->hseq + 1;
    vx_put64(h + 8, seq);
    if (file_guid) memcpy(h + 16, file_guid, 16);
    if (data_guid) memcpy(h + 32, data_guid, 16);
    memcpy(h + 48, log_guid, 16);
    vx_put32(h + 4, 0);
    vx_put32(h + 4, vhdx_crc32c(0, h, VX_SECTOR));
    int slot = !v->hslot;
    if (!v->io.pwrite(v->io.ctx, slot ? VX_HDR2 : VX_HDR1, h, VX_SECTOR) || !v->io.flush(v->io.ctx))
        return vx_fail(v, "cannot write its header");
    memcpy(v->hdr, h, VX_SECTOR);
    v->hslot = slot;
    v->hseq = seq;
    return 1;
}
/* both headers, so the older one never names a log that is gone */
static int vx_hdr_put2(Vhdx *v, const uint8_t *file_guid, const uint8_t *data_guid, const uint8_t log_guid[16])
{
    return vx_hdr_put(v, file_guid, data_guid, log_guid) && vx_hdr_put(v, NULL, NULL, log_guid);
}

/* ------------------------------------------------------------ the log */
typedef struct {
    uint32_t off, len, tail, ndesc;
    uint64_t seq, flushed, last;
} VxEnt;

/* sector k of the entry at off, in the log buffer (entries wrap around its end) */
static const uint8_t *vx_log_sec(const uint8_t *log, uint32_t loglen, uint32_t off, uint32_t k)
{
    return log + ((uint64_t)off + (uint64_t)k * VX_SECTOR) % loglen;
}
/* The entry header at off: its fields checked, nothing more (cheap: the
 * scan for heads looks at every sector). */
static int vx_ent_head(const Vhdx *v, const uint8_t *log, uint32_t off, VxEnt *e)
{
    const uint8_t *h = log + off;
    if (memcmp(h, "loge", 4) || memcmp(h + 32, v->hdr + 48, 16)) return 0;
    e->off = off;
    e->len = vx_le32(h + 8);
    e->tail = vx_le32(h + 12);
    e->seq = vx_le64(h + 16);
    e->ndesc = vx_le32(h + 24);
    e->flushed = vx_le64(h + 48);
    e->last = vx_le64(h + 56);
    if (!e->len || e->len % VX_SECTOR || e->len > v->log_len || e->tail % VX_SECTOR || e->tail >= v->log_len) return 0;
    if (!e->seq || e->flushed > VHDX_FILE_MAX || e->last > VHDX_FILE_MAX) return 0;
    if (e->ndesc > e->len / 32) return 0;   /* (bounds the sum below) */
    uint32_t dsec = (64 + 32 * e->ndesc + VX_SECTOR - 1) / VX_SECTOR;
    return dsec <= e->len / VX_SECTOR;
}
/* descriptor i of an entry: 32 bytes in its descriptor sectors (never across one) */
static const uint8_t *vx_desc(const Vhdx *v, const uint8_t *log, const VxEnt *e, uint32_t i)
{
    uint32_t r = 64 + 32 * i;
    return vx_log_sec(log, v->log_len, e->off, r / VX_SECTOR) + r % VX_SECTOR;
}
/* Where a replay may write: not the identifier and headers, not the log,
 * inside the largest file the format allows. */
static int vx_replay_target_ok(const Vhdx *v, uint64_t off, uint64_t len)
{
    if (off % VX_SECTOR || !len || len % VX_SECTOR || len > VHDX_FILE_MAX || off > VHDX_FILE_MAX - len) return 0;
    return !vx_overlap(off, len, 0, VX_RT1) && !vx_overlap(off, len, v->log_off, v->log_len);
}
/* The whole entry checked: CRC-32C, descriptors, data sectors, targets.
 * *zeros: the bytes its zero descriptors write. */
static int vx_ent_full(const Vhdx *v, const uint8_t *log, const VxEnt *e, uint64_t *zeros)
{
    uint32_t nsec = e->len / VX_SECTOR, dsec = (64 + 32 * e->ndesc + VX_SECTOR - 1) / VX_SECTOR;
    uint32_t c = 0;
    for (uint32_t k = 0; k < nsec; k++) {
        const uint8_t *s = vx_log_sec(log, v->log_len, e->off, k);
        if (!k) {
            static const uint8_t z[4];
            c = vhdx_crc32c(c, s, 4);
            c = vhdx_crc32c(c, z, 4);
            c = vhdx_crc32c(c, s + 8, VX_SECTOR - 8);
        } else {
            c = vhdx_crc32c(c, s, VX_SECTOR);
        }
    }
    if (c != vx_le32(log + e->off + 4)) return 0;
    uint32_t ndata = 0;
    *zeros = 0;
    for (uint32_t i = 0; i < e->ndesc; i++) {
        const uint8_t *d = vx_desc(v, log, e, i);
        uint64_t fo = vx_le64(d + 16);
        if (vx_le64(d + 24) != e->seq) return 0;
        if (!memcmp(d, "desc", 4)) {
            if (dsec + ndata >= nsec || !vx_replay_target_ok(v, fo, VX_SECTOR)) return 0;
            const uint8_t *s = vx_log_sec(log, v->log_len, e->off, dsec + ndata);
            uint64_t sq = (uint64_t)vx_le32(s + 4) << 32 | vx_le32(s + VX_SECTOR - 4);
            if (memcmp(s, "data", 4) || sq != e->seq) return 0;
            ndata++;
        } else if (!memcmp(d, "zero", 4)) {
            uint64_t zl = vx_le64(d + 8);
            if (!vx_replay_target_ok(v, fo, zl) || zl > VHDX_REPLAY_ZERO_MAX - *zeros) return 0;
            *zeros += zl;
        } else {
            return 0;
        }
    }
    return dsec + ndata == nsec;
}
/* The sequence ending at head: from head's tail, consecutive valid entries
 * up to head. 1 = it is whole; *n entries, *zeros as above. */
static int vx_seq_ok(const Vhdx *v, const uint8_t *log, const VxEnt *head, uint32_t *n, uint64_t *zeros)
{
    uint32_t cur = head->tail, steps = v->log_len / VX_SECTOR;
    uint64_t total = 0, prev = 0, z = 0;
    *zeros = 0;
    for (uint32_t i = 0; i < steps; i++) {
        VxEnt e;
        if (!vx_ent_head(v, log, cur, &e) || (i && e.seq != prev + 1) || !vx_ent_full(v, log, &e, &z)) return 0;
        total += e.len;
        if (total > v->log_len || z > VHDX_REPLAY_ZERO_MAX - *zeros) return 0;
        *zeros += z;
        if (cur == head->off) { *n = i + 1; return e.seq == head->seq; }
        prev = e.seq;
        cur = (uint32_t)(((uint64_t)cur + e.len) % v->log_len);
    }
    return 0;
}
static int vx_ent_cmp(const void *a, const void *b)
{
    uint64_t x = ((const VxEnt *)a)->seq, y = ((const VxEnt *)b)->seq;
    return x < y ? 1 : x > y ? -1 : 0;
}
/* zeros into [off, off + len) of the file; what lies at or past its end is
 * left to the file growing (new space reads as zeros) */
/* read-only replay: the change recorded instead of written */
static int vx_ov_add(Vhdx *v, uint64_t off, uint64_t len, const uint8_t *data)
{
    if (v->nov == v->ovcap) {
        uint32_t cap = v->ovcap ? 2 * v->ovcap : 64;
        struct VxOv *n = (struct VxOv *)realloc(v->ov, sizeof *n * cap);
        if (!n) return 0;
        v->ov = n;
        v->ovcap = cap;
    }
    uint8_t *d = NULL;
    if (data && !(d = (uint8_t *)malloc((size_t)len))) return 0;
    if (d) memcpy(d, data, (size_t)len);
    v->ov[v->nov].off = off;
    v->ov[v->nov].len = len;
    v->ov[v->nov].data = d;
    v->nov++;
    if (off + len > v->fsize) v->fsize = off + len;
    return 1;
}
/* the file as the replay would leave it: its bytes (zeros past its end), then the changes in order */
static int vx_ov_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    Vhdx *v = (Vhdx *)ctx;
    uint8_t *p = (uint8_t *)buf;
    uint64_t have = off < v->rio.size ? v->rio.size - off : 0;
    uint32_t k = have < n ? (uint32_t)have : n;
    if (k && !v->rio.pread(v->rio.ctx, off, p, k)) return 0;
    memset(p + k, 0, n - k);
    for (uint32_t i = 0; i < v->nov; i++) {
        const struct VxOv *o = &v->ov[i];
        uint64_t a = o->off > off ? o->off : off, z = o->off + o->len < off + n ? o->off + o->len : off + n;
        if (a >= z) continue;
        if (o->data) memcpy(p + (a - off), o->data + (a - o->off), (size_t)(z - a));
        else memset(p + (a - off), 0, (size_t)(z - a));
    }
    return 1;
}
static void vx_ov_free(Vhdx *v)
{
    for (uint32_t i = 0; i < v->nov; i++) free(v->ov[i].data);
    free(v->ov);
    v->ov = NULL;
    v->nov = v->ovcap = 0;
}
static int vx_write_zeros(Vhdx *v, uint64_t off, uint64_t len)
{
    if (!v->rw) return vx_ov_add(v, off, len, NULL);
    static const uint8_t z[64 << 10];
    uint64_t end = off + len;
    for (uint64_t p = off; p < end && p < v->fsize; ) {
        uint64_t k = end - p;
        if (k > sizeof z) k = sizeof z;
        if (!v->io.pwrite(v->io.ctx, p, z, (uint32_t)k)) return 0;
        p += k;
    }
    if (end > v->fsize) {
        if (!v->io.resize(v->io.ctx, end)) return 0;
        v->fsize = end;
    }
    return 1;
}
static int vx_apply(Vhdx *v, const uint8_t *log, const VxEnt *e)
{
    uint32_t dsec = (64 + 32 * e->ndesc + VX_SECTOR - 1) / VX_SECTOR, ndata = 0;
    for (uint32_t i = 0; i < e->ndesc; i++) {
        const uint8_t *d = vx_desc(v, log, e, i);
        uint64_t fo = vx_le64(d + 16);
        if (!memcmp(d, "desc", 4)) {
            uint8_t sec[VX_SECTOR];
            const uint8_t *s = vx_log_sec(log, v->log_len, e->off, dsec + ndata++);
            memcpy(sec, d + 8, 8);                          /* leading bytes */
            memcpy(sec + 8, s + 8, VX_SECTOR - 12);
            memcpy(sec + VX_SECTOR - 4, d + 4, 4);          /* trailing bytes */
            if (!v->rw) { if (!vx_ov_add(v, fo, VX_SECTOR, sec)) return 0; continue; }
            if (!v->io.pwrite(v->io.ctx, fo, sec, VX_SECTOR)) return 0;
            if (fo + VX_SECTOR > v->fsize) v->fsize = fo + VX_SECTOR;
        } else if (!vx_write_zeros(v, fo, vx_le64(d + 8))) {
            return 0;
        }
    }
    return 1;
}
/* -1 refused (v->err), 0 nothing to replay, 1 replayed */
static int vx_replay(Vhdx *v)
{
    if (vx_zero16(v->hdr + 48)) return 0;
    uint8_t *log = (uint8_t *)malloc(v->log_len);
    VxEnt *ent = (VxEnt *)malloc(sizeof *ent * (v->log_len / VX_SECTOR));
    int r = -1;
    if (!log || !ent) { vx_fail(v, "out of memory"); goto done; }
    if (!v->io.pread(v->io.ctx, v->log_off, log, v->log_len)) { vx_fail(v, "cannot read its log"); goto done; }
    uint32_t nent = 0;
    for (uint32_t o = 0; o < v->log_len; o += VX_SECTOR)
        if (vx_ent_head(v, log, o, &ent[nent])) nent++;
    qsort(ent, nent, sizeof *ent, vx_ent_cmp);
    int found = -1;
    uint32_t nseq = 0;
    uint64_t zeros = 0;
    for (uint32_t i = 0; i < nent && i < VHDX_LOG_TRIES && found < 0; i++)
        if (vx_seq_ok(v, log, &ent[i], &nseq, &zeros)) found = (int)i;
    if (found < 0) {
        r = nent >= VHDX_LOG_TRIES ? (vx_fail(v, "its log has more than %d damaged entries", VHDX_LOG_TRIES), -1) : 0;
        if (!r && v->rw) r = vx_hdr_put2(v, NULL, NULL, (const uint8_t[16]){0}) ? 0 : -1;   /* nothing valid: empty it */
        goto done;
    }
    const VxEnt head = ent[found];
    if (head.flushed > v->fsize) { vx_fail(v, "the file is shorter than its log says it was (truncated?)"); goto done; }
    if (!v->rw) {
        /* read-only (a parent in a chain, a file another program holds):
         * the replay is laid over the file in memory, the file unchanged */
        uint32_t c = head.tail;
        for (uint32_t i = 0; i < nseq; i++) {
            VxEnt e;
            vx_ent_head(v, log, c, &e);
            if (!vx_apply(v, log, &e)) { vx_fail(v, "out of memory for its log's changes"); goto done; }
            c = (uint32_t)(((uint64_t)c + e.len) % v->log_len);
        }
        if (head.last > v->fsize) v->fsize = (head.last + VHDX_MB - 1) / VHDX_MB * VHDX_MB;
        v->rio = v->io;
        v->io.pread = vx_ov_pread;
        v->io.ctx = v;
        v->replayed = 1;
        r = 1;
        goto done;
    }
    /* the whole sequence is checked; now it is written, oldest entry first */
    uint32_t cur = head.tail;
    for (uint32_t i = 0; i < nseq; i++) {
        VxEnt e;
        vx_ent_head(v, log, cur, &e);
        if (!vx_apply(v, log, &e)) { vx_fail(v, "cannot write its log's changes into it"); goto done; }
        cur = (uint32_t)(((uint64_t)cur + e.len) % v->log_len);
    }
    if (!v->io.flush(v->io.ctx)) { vx_fail(v, "cannot flush the replayed log"); goto done; }
    if (head.last > v->fsize) {
        uint64_t to = (head.last + VHDX_MB - 1) / VHDX_MB * VHDX_MB;
        if (!v->io.resize(v->io.ctx, to) || !v->io.flush(v->io.ctx)) { vx_fail(v, "cannot extend the file as its log says"); goto done; }
        v->fsize = to;
    }
    if (!vx_hdr_put2(v, NULL, NULL, (const uint8_t[16]){0})) goto done;
    v->replayed = 1;
    r = 1;
done:
    free(log);
    free(ent);
    return r;
}

/* ------------------------------------------------------------ regions and metadata */
static int vx_region_ok(const Vhdx *v, uint64_t off, uint32_t len)
{
    return off >= VHDX_MB && !(off % VHDX_MB) && len && !(len % VHDX_MB) && off <= VHDX_FILE_MAX && off + len <= v->fsize;
}
static int vx_region_table(Vhdx *v, const uint8_t *t)
{
    if (memcmp(t, "regi", 4) || vx_le32(t + 4) != vx_crc_skip(t, VX_RT_LEN, 4)) return 0;
    uint32_t n = vx_le32(t + 8);
    if (n > VHDX_TABLE_ENTRIES) return vx_fail(v, "its region table has %u entries (at most %u)", n, VHDX_TABLE_ENTRIES);
    int have_bat = 0, have_meta = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *r = t + 16 + 32 * i;
        uint64_t off = vx_le64(r + 16);
        uint32_t len = vx_le32(r + 24), req = vx_le32(r + 28) & 1;
        int bat = !memcmp(r, vx_g_bat, 16), meta = !memcmp(r, vx_g_meta, 16);
        if (!bat && !meta) {
            if (req) return vx_fail(v, "it needs a region vslop does not know (a newer format?)");
            continue;
        }
        if ((bat && have_bat++) || (meta && have_meta++)) return vx_fail(v, "its region table lists a region twice");
        if (!vx_region_ok(v, off, len)) return vx_fail(v, "its %s region lies outside the file", bat ? "BAT" : "metadata");
        if (bat) { v->bat_off = off; v->bat_len = len; }
        else { v->meta_off = off; v->meta_len = len; }
    }
    if (!have_bat || !have_meta) return vx_fail(v, "its region table has no %s region", have_bat ? "metadata" : "BAT");
    if (vx_overlap(v->bat_off, v->bat_len, v->meta_off, v->meta_len) || vx_overlap(v->bat_off, v->bat_len, v->log_off, v->log_len) ||
        vx_overlap(v->meta_off, v->meta_len, v->log_off, v->log_len))
        return vx_fail(v, "its log, BAT and metadata overlap");
    return 1;
}
static int vx_regions(Vhdx *v)
{
    uint8_t *t = (uint8_t *)malloc(VX_RT_LEN);
    if (!t) return vx_fail(v, "out of memory");
    int ok = 0;
    v->err[0] = 0;
    for (int i = 0; i < 2 && !ok && !v->err[0]; i++)
        ok = v->io.pread(v->io.ctx, i ? VX_RT2 : VX_RT1, t, VX_RT_LEN) && vx_region_table(v, t);
    free(t);
    if (!ok && !v->err[0]) vx_fail(v, "neither of its region tables is valid (signature or CRC-32C)");
    return ok;
}
/* ------------------------------------------------------------ the parent locator */
static const uint8_t vx_g_loctype[16] = VX_GUID(0xB04AEFB7, 0xD19E, 0x4A81, 0xB7, 0x89, 0x25, 0xB8, 0xE9, 0x44, 0x59, 0x13);
static int vx_hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
/* "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" (UTF-16LE, n units) -> the GUID as stored */
static int vx_guid_parse16(const uint8_t *u, uint32_t n, uint8_t g[16])
{
    static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    if (n != 38) return 0;
    char t[39];
    for (uint32_t i = 0; i < n; i++) {
        uint16_t c = vx_le16(u + 2 * i);
        if (c > 0x7F) return 0;
        t[i] = (char)c;
    }
    t[38] = 0;
    if (t[0] != '{' || t[37] != '}' || t[9] != '-' || t[14] != '-' || t[19] != '-' || t[24] != '-') return 0;
    uint8_t raw[16];
    int k = 0;
    for (int i = 1; i < 37; i++) {
        if (t[i] == '-') continue;
        int hi = vx_hexval(t[i]), lo = i + 1 < 37 ? vx_hexval(t[i + 1]) : -1;
        if (hi < 0 || lo < 0 || k >= 16) return 0;
        raw[k++] = (uint8_t)(hi << 4 | lo);
        i++;
    }
    if (k != 16) return 0;
    for (int i = 0; i < 16; i++) g[order[i]] = raw[i];
    return 1;
}
/* the GUID as stored -> "{...}" in UTF-16LE: 76 bytes */
static void vx_guid_text16(const uint8_t g[16], uint8_t out[76])
{
    static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    static const char hx[] = "0123456789ABCDEF";
    char t[39];
    int o = 0;
    t[o++] = '{';
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) t[o++] = '-';
        t[o++] = hx[g[order[i]] >> 4];
        t[o++] = hx[g[order[i]] & 15];
    }
    t[o++] = '}';
    for (int i = 0; i < 38; i++) vx_put16(out + 2 * i, (uint16_t)t[i]);
}
/* the key at u (n units) is the ASCII text k */
static int vx_key_is(const uint8_t *u, uint32_t n, const char *k)
{
    if (n != strlen(k)) return 0;
    for (uint32_t i = 0; i < n; i++) if (vx_le16(u + 2 * i) != (uint8_t)k[i]) return 0;
    return 1;
}
/* The parent locator item (par_off, par_len), parsed into v->par. */
static int vx_locator(Vhdx *v)
{
    if (v->par_len < 20 || v->par_len > VHDX_LOCATOR_MAX) return vx_fail(v, "its parent locator has %u bytes", v->par_len);
    uint8_t *b = (uint8_t *)malloc(v->par_len);
    if (!b) return vx_fail(v, "out of memory");
    int ok = 0, seen[5] = { 0 };
    if (!v->io.pread(v->io.ctx, v->meta_off + v->par_off, b, v->par_len)) { vx_fail(v, "cannot read its parent locator"); goto done; }
    if (memcmp(b, vx_g_loctype, 16)) { vx_fail(v, "its parent locator is of a type vslop does not know"); goto done; }
    uint32_t cnt = vx_le16(b + 18);
    if (cnt > VHDX_LOCATOR_KEYS || 20 + 12 * cnt > v->par_len) { vx_fail(v, "its parent locator has %u entries", cnt); goto done; }
    memset(&v->par, 0, sizeof v->par);
    for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t *e = b + 20 + 12 * i;
        uint32_t ko = vx_le32(e), vo = vx_le32(e + 4), kl = vx_le16(e + 8), vl = vx_le16(e + 10);
        if (!kl || !vl || kl % 2 || vl % 2 || ko > v->par_len || kl > v->par_len - ko || vo > v->par_len || vl > v->par_len - vo)
            { vx_fail(v, "an entry of its parent locator lies outside it"); goto done; }
        const uint8_t *k = b + ko, *val = b + vo;
        uint32_t ku = kl / 2, vu = vl / 2;
        int which = vx_key_is(k, ku, "parent_linkage") ? 0 : vx_key_is(k, ku, "parent_linkage2") ? 1 :
                    vx_key_is(k, ku, "relative_path") ? 2 : vx_key_is(k, ku, "absolute_win32_path") ? 3 :
                    vx_key_is(k, ku, "volume_path") ? 4 : -1;
        if (which < 0) continue;   /* a key vslop does not use */
        if (seen[which]++) { vx_fail(v, "its parent locator has a key twice"); goto done; }
        int good = which == 0 ? vx_guid_parse16(val, vu, v->par.linkage) :
                   which == 1 ? (v->par.has_linkage2 = vx_guid_parse16(val, vu, v->par.linkage2)) :
                   which == 2 ? utf16_path_to8(val, vu, v->par.rel) :
                   which == 3 ? utf16_path_to8(val, vu, v->par.abs) : 1;
        if (!good) { vx_fail(v, "a value in its parent locator is not valid"); goto done; }
    }
    if (!seen[0]) { vx_fail(v, "its parent locator has no parent_linkage"); goto done; }
    if (!v->par.rel[0] && !v->par.abs[0]) { vx_fail(v, "its parent locator names no path"); goto done; }
    ok = 1;
done:
    free(b);
    return ok;
}
/* The locator item for (linkage, rel, abs): *n bytes into out (VHDX_LOCATOR_MAX). 1 = ok. */
static int vx_locator_build(const uint8_t linkage[16], const char *rel, const char *abs, uint8_t *out, uint32_t *n)
{
    static uint8_t r16[2 * VHDX_PATH_UNITS], a16[2 * VHDX_PATH_UNITS];
    int ru = rel && rel[0] ? utf16_path_from8(rel, r16) : 0, au = abs && abs[0] ? utf16_path_from8(abs, a16) : 0;
    if (ru < 0 || au < 0 || (!ru && !au)) return 0;
    static const char *const keys[3] = { "parent_linkage", "relative_path", "absolute_win32_path" };
    uint8_t g16[76];
    vx_guid_text16(linkage, g16);
    const uint8_t *vals[3] = { g16, r16, a16 };
    uint32_t vlen[3] = { 76, (uint32_t)ru * 2, (uint32_t)au * 2 };
    uint32_t cnt = 0;
    for (int i = 0; i < 3; i++) cnt += vlen[i] > 0;
    memset(out, 0, VHDX_LOCATOR_MAX);
    memcpy(out, vx_g_loctype, 16);
    vx_put16(out + 18, (uint16_t)cnt);
    uint32_t o = 20 + 12 * cnt, e = 20;
    for (int i = 0; i < 3; i++) {
        if (!vlen[i]) continue;
        uint32_t kl = (uint32_t)strlen(keys[i]) * 2;
        if (o + kl + vlen[i] > VHDX_LOCATOR_MAX) return 0;
        vx_put32(out + e, o);
        for (uint32_t j = 0; j < kl / 2; j++) vx_put16(out + o + 2 * j, (uint16_t)keys[i][j]);
        o += kl;
        vx_put32(out + e + 4, o);
        memcpy(out + o, vals[i], vlen[i]);
        o += vlen[i];
        vx_put16(out + e + 8, (uint16_t)kl);
        vx_put16(out + e + 10, (uint16_t)vlen[i]);
        e += 12;
    }
    *n = o;
    return 1;
}

/* one known metadata item's value: exactly len bytes */
static int vx_meta_item(Vhdx *v, uint32_t off, uint32_t ilen, uint8_t *out, uint32_t len)
{
    if (ilen != len) return vx_fail(v, "a metadata item has %u bytes, not %u", ilen, len);
    return v->io.pread(v->io.ctx, v->meta_off + off, out, len) || vx_fail(v, "cannot read its metadata");
}
static int vx_metadata(Vhdx *v)
{
    uint8_t *t = (uint8_t *)malloc(VX_META_TABLE);
    if (!t) return vx_fail(v, "out of memory");
    int ok = 0;
    if (!v->io.pread(v->io.ctx, v->meta_off, t, VX_META_TABLE)) { vx_fail(v, "cannot read its metadata"); goto done; }
    if (memcmp(t, "metadata", 8)) { vx_fail(v, "its metadata table has no signature"); goto done; }
    uint16_t n = vx_le16(t + 10);
    if (n > VHDX_TABLE_ENTRIES) { vx_fail(v, "its metadata table has %u entries (at most %u)", n, VHDX_TABLE_ENTRIES); goto done; }
    const uint8_t *const known[] = { vx_g_fparam, vx_g_vsize, vx_g_lss, vx_g_pss, vx_g_page83, vx_g_parent };
    int have[6] = { 0 };
    uint8_t fp[8], vs[8], ls[4], ps[4];
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *m = t + 32 + 32 * i;
        uint32_t off = vx_le32(m + 16), len = vx_le32(m + 20), flags = vx_le32(m + 24);
        int k = -1;
        for (int j = 0; j < 6 && k < 0; j++) if (!memcmp(m, known[j], 16)) k = j;
        if (len && (off < VX_META_TABLE || off > v->meta_len || len > v->meta_len - off)) {
            vx_fail(v, "a metadata item lies outside the metadata region");
            goto done;
        }
        if (k < 0 || (flags & 1)) {   /* unknown, or a user item (never ours) */
            if ((flags & 4) && k < 0) { vx_fail(v, "it needs a metadata item vslop does not know (a newer format?)"); goto done; }
            continue;
        }
        if (have[k]++) { vx_fail(v, "its metadata lists an item twice"); goto done; }
        if (k == 1) v->vsize_off = off;
        if (k == 5) { v->par_off = off; v->par_len = len; v->par_ent = i; }
        int r = k == 0 ? vx_meta_item(v, off, len, fp, 8) : k == 1 ? vx_meta_item(v, off, len, vs, 8) :
                k == 2 ? vx_meta_item(v, off, len, ls, 4) : k == 3 ? vx_meta_item(v, off, len, ps, 4) :
                k == 4 ? vx_meta_item(v, off, len, v->page83, 16) : 1;
        if (!r) goto done;
    }
    if (!have[0] || !have[1] || !have[2] || !have[3] || !have[4]) { vx_fail(v, "its metadata lacks a required item"); goto done; }
    v->block = vx_le32(fp);
    v->fixed = vx_le32(fp + 4) & 1;
    v->has_parent = (vx_le32(fp + 4) >> 1) & 1;
    v->size = vx_le64(vs);
    v->lss = vx_le32(ls);
    v->pss = vx_le32(ps);
    if (v->block < VHDX_MB || v->block > (256u << 20) || (v->block & (v->block - 1)))
        { vx_fail(v, "a block size of %u bytes (1 MB to 256 MB, a power of two)", v->block); goto done; }
    if ((v->lss != 512 && v->lss != 4096) || (v->pss != 512 && v->pss != 4096))
        { vx_fail(v, "sector sizes %u/%u (512 or 4096)", v->lss, v->pss); goto done; }
    if (!v->size || v->size > VHDX_SIZE_MAX || v->size % v->lss)
        { vx_fail(v, "a disk size of %llu bytes (whole sectors, at most 64 TB)", (unsigned long long)v->size); goto done; }
    if (v->has_parent && !have[5]) { vx_fail(v, "it is a differencing disk without a parent locator"); goto done; }
    ok = !v->has_parent || vx_locator(v);
done:
    free(t);
    return ok;
}

/* ------------------------------------------------------------ the BAT */
static uint64_t vx_bat_get(const Vhdx *v, uint32_t i) { return vx_le64(v->bat + (size_t)i * 8); }
static uint32_t vx_bat_index(const Vhdx *v, uint32_t b) { return b + b / v->chunk; }
/* bytes of block b the disk uses, rounded up to whole MB (the last block can be short) */
static uint64_t vx_block_need(const Vhdx *v, uint32_t b)
{
    uint64_t left = v->size - (uint64_t)b * v->block;
    if (left >= v->block) return v->block;
    return (left + VHDX_MB - 1) / VHDX_MB * VHDX_MB;
}
static int vx_bat(Vhdx *v)
{
    v->chunk = (uint32_t)((((uint64_t)1 << 23) * v->lss) / v->block);
    uint64_t nb = (v->size + v->block - 1) / v->block;
    uint64_t nbat = v->has_parent ? (nb + v->chunk - 1) / v->chunk * ((uint64_t)v->chunk + 1) : nb + (nb - 1) / v->chunk;
    if (nbat > VHDX_BAT_MAX) return vx_fail(v, "its BAT has %llu entries (vslop takes at most %u: a larger block size)", (unsigned long long)nbat, VHDX_BAT_MAX);
    if (nbat * 8 > v->bat_len) return vx_fail(v, "its BAT region is too small for the disk");
    v->nblocks = (uint32_t)nb;
    v->nbat = (uint32_t)nbat;
    v->bat_bytes = (size_t)((nbat * 8 + VX_SECTOR - 1) / VX_SECTOR * VX_SECTOR);
    if (!(v->bat = (uint8_t *)malloc(v->bat_bytes))) return vx_fail(v, "out of memory");
    if (!v->io.pread(v->io.ctx, v->bat_off, v->bat, (uint32_t)v->bat_bytes)) return vx_fail(v, "cannot read its BAT");
    for (uint32_t i = 0; i < v->nbat; i++) {
        uint64_t e = vx_bat_get(v, i), off = e & VX_OFF_MASK;
        uint32_t st = (uint32_t)(e & 7);
        if ((i + 1) % (v->chunk + 1) == 0) {   /* a sector bitmap block */
            if (st != VX_NOT_PRESENT && st != VX_SB_PRESENT) return vx_fail(v, "BAT entry %u has state %u", i, st);
            if (st == VX_SB_PRESENT && (off > VHDX_FILE_MAX || off + VHDX_MB > v->fsize || vx_in_structs(v, off, VHDX_MB)))
                return vx_fail(v, "BAT entry %u points outside the file's data", i);
            continue;
        }
        uint32_t b = i - i / (v->chunk + 1);
        if (b >= v->nblocks) {   /* a differencing disk's BAT is whole chunks: entries past the disk hold nothing */
            if (st != VX_NOT_PRESENT) return vx_fail(v, "BAT entry %u lies past the disk's end", i);
            continue;
        }
        switch (st) {
        case VX_NOT_PRESENT: case VX_UNDEFINED: case VX_ZERO: case VX_UNMAPPED: case VX_UNMAPPED_OLD:
            break;
        case VX_PARTIAL:
            if (!v->has_parent) return vx_fail(v, "BAT entry %u is partly present in a disk without a parent", i);
            /* fall through */
        case VX_FULL: {
            uint64_t need = vx_block_need(v, b);
            if (off > VHDX_FILE_MAX || off + need > v->fsize || vx_in_structs(v, off, need))
                return vx_fail(v, "BAT entry %u points outside the file's data", i);
            break; }
        default:
            return vx_fail(v, "BAT entry %u has state %u", i, st);
        }
    }
    return 1;
}

/* ------------------------------------------------------------ open, close */
Vhdx *vhdx_open(const VhdxIo *io, int rw, unsigned flags, char *err, size_t errn)
{
    Vhdx *v = (Vhdx *)calloc(1, sizeof *v);
    if (!v) { snprintf(err, errn, "out of memory"); return NULL; }
    v->io = *io;
    v->flags = flags;
    v->rw = rw && io->pwrite && io->flush && io->resize && io->random;
    v->fsize = io->size;
    uint8_t id[8];
    int ok = 0;
    if (rw && !v->rw) vx_fail(v, "no way to write it");
    else if (v->fsize < 3ull * VHDX_MB || v->fsize > VHDX_FILE_MAX) vx_fail(v, "a file of %llu bytes cannot be a VHDX", (unsigned long long)v->fsize);
    else if (!io->pread(io->ctx, 0, id, 8) || !vhdx_probe(id, 8)) vx_fail(v, "no VHDX file identifier");
    else if (!vx_headers(v) || vx_replay(v) < 0 || !vx_regions(v) || !vx_metadata(v)) ;
    else if (v->has_parent && !(flags & VHDX_ALLOW_PARENT))
        vx_fail(v, "it is a differencing disk (a snapshot or linked clone of another VHDX): not supported yet");
    else ok = vx_bat(v);
    if (!ok) {
        snprintf(err, errn, "%s", v->err[0] ? v->err : "damaged");
        vx_ov_free(v);
        free(v->bat);
        free(v);
        return NULL;
    }
    return v;
}
void vhdx_info(const Vhdx *v, VhdxInfo *o)
{
    memset(o, 0, sizeof *o);
    o->size = v->size;
    o->block = v->block;
    o->lss = v->lss;
    o->pss = v->pss;
    o->has_parent = v->has_parent;
    o->fixed = v->fixed;
    o->replayed = v->replayed;
    memcpy(o->page83, v->page83, 16);
    memcpy(o->data_guid, v->hdr + 32, 16);
    for (uint32_t b = 0; v->bat && b < v->nblocks; b++)
        o->blocks_present += (vx_bat_get(v, vx_bat_index(v, b)) & 7) == VX_FULL;
}
const char *vhdx_error(const Vhdx *v) { return v->err; }
uint64_t vhdx_file_size(const Vhdx *v) { return v->fsize; }
int vhdx_flush(Vhdx *v)
{
    if (!v->rw) return 1;
    return v->io.flush(v->io.ctx) || vx_fail(v, "cannot flush it");
}
static int vx_settle(Vhdx *v);
int vhdx_close(Vhdx *v)
{
    if (!v) return 1;
    int ok = 1;
    if (v->session) {
        static const uint8_t none[16];
        ok = vx_settle(v) && v->io.flush(v->io.ctx) && vx_hdr_put2(v, NULL, NULL, none);
    }
    free(v->undo.was);
    vx_ov_free(v);
    free(v->bat);
    free(v);
    return ok;
}

/* ------------------------------------------------------------ reading and writing */
static int vx_range_ok(Vhdx *v, uint64_t off, uint32_t n)
{
    if (!v->bat || off > v->size || n > v->size - off) return vx_fail(v, "a request outside the disk");
    return 1;
}
/* what [off, off + k) of block b holds when it is not fully present here:
 * the parent's (or zeros), or zeros this file records */
static int vx_inherits(const Vhdx *v, uint32_t st)
{
    return v->has_parent && (st == VX_NOT_PRESENT || st == VX_UNDEFINED);
}
static int vx_parent_read(Vhdx *v, uint64_t off, uint8_t *p, uint32_t k)
{
    if (!v->prd) return vx_fail(v, "its parent disk is not open");
    return v->prd(v->pctx, off, p, k) || vx_fail(v, "cannot read its parent disk");
}
/* The sector bitmap bits of [off, off + k) (one block): bm gets one byte
 * per sector (1 = present here). */
static int vx_bitmap(Vhdx *v, uint64_t off, uint32_t k, uint8_t *bm)
{
    uint32_t b = (uint32_t)(off / v->block), c = b / v->chunk;
    uint64_t e = vx_bat_get(v, c * (v->chunk + 1) + v->chunk);
    if ((e & 7) != VX_SB_PRESENT) return vx_fail(v, "a partly present block has no sector bitmap");
    uint64_t s0 = (off - (uint64_t)c * v->chunk * v->block) / v->lss, s1 = s0 + (k + v->lss - 1) / v->lss;
    uint64_t b0 = s0 / 8, b1 = (s1 + 7) / 8;   /* bytes of the 1 MB bitmap, inside it */
    uint8_t tmp[4096];
    for (uint64_t at = b0; at < b1; at += sizeof tmp) {
        uint32_t m = (uint32_t)(b1 - at < sizeof tmp ? b1 - at : sizeof tmp);
        if (!v->io.pread(v->io.ctx, (e & VX_OFF_MASK) + at, tmp, m)) return vx_fail(v, "cannot read a sector bitmap");
        for (uint64_t s = at * 8 > s0 ? at * 8 : s0; s < s1 && s < (at + m) * 8; s++)
            bm[s - s0] = tmp[s / 8 - at] >> (s % 8) & 1;
    }
    return 1;
}
/* a partly present block's [off, off + k): present sectors from the file at
 * base (the block's data), the others from the parent */
static int vx_read_partial(Vhdx *v, uint64_t off, uint8_t *p, uint32_t k, uint64_t base)
{
    uint32_t ns = (uint32_t)((off % v->lss + k + v->lss - 1) / v->lss);
    uint8_t *bm = (uint8_t *)malloc(ns);
    if (!bm) return vx_fail(v, "out of memory");
    int ok = vx_bitmap(v, off - off % v->lss, (uint32_t)(ns * v->lss), bm);
    uint64_t in0 = off % v->block, first = off - off % v->lss;
    for (uint32_t i = 0; ok && i < ns; ) {
        uint32_t j = i;
        while (j < ns && bm[j] == bm[i]) j++;
        uint64_t a = first + (uint64_t)i * v->lss, z = first + (uint64_t)j * v->lss;
        if (a < off) a = off;
        if (z > off + k) z = off + k;
        uint32_t m = (uint32_t)(z - a);
        ok = bm[i] ? (v->io.pread(v->io.ctx, base + in0 + (a - off), p + (a - off), m) || vx_fail(v, "cannot read it"))
                   : vx_parent_read(v, a, p + (a - off), m);
        i = j;
    }
    free(bm);
    return ok;
}
int vhdx_read(Vhdx *v, uint64_t off, void *buf, uint32_t n)
{
    if (!vx_range_ok(v, off, n)) return 0;
    uint8_t *p = (uint8_t *)buf;
    while (n) {
        uint32_t b = (uint32_t)(off / v->block), in = (uint32_t)(off % v->block);
        uint32_t k = v->block - in < n ? v->block - in : n;
        uint64_t e = vx_bat_get(v, vx_bat_index(v, b));
        uint32_t st = (uint32_t)(e & 7);
        if (st == VX_FULL) {
            if (!v->io.pread(v->io.ctx, (e & VX_OFF_MASK) + in, p, k)) return vx_fail(v, "cannot read it");
        } else if (st == VX_PARTIAL) {
            if (!vx_read_partial(v, off, p, k, e & VX_OFF_MASK)) return 0;
        } else if (vx_inherits(v, st)) {
            if (!vx_parent_read(v, off, p, k)) return 0;
        } else {
            memset(p, 0, k);   /* zero, unmapped (or nothing, without a parent): zeros */
        }
        p += k; off += k; n -= k;
    }
    return 1;
}
int vhdx_hole(const Vhdx *v, uint64_t off, uint64_t n)
{
    if (!v->bat || v->has_parent || off > v->size || n > v->size - off) return 0;
    for (uint64_t end = off + n; off < end; off = (off / v->block + 1) * v->block)
        if ((vx_bat_get(v, vx_bat_index(v, (uint32_t)(off / v->block))) & 7) == VX_FULL) return 0;
    return 1;
}
int vhdx_extent(const Vhdx *v, uint64_t off, uint64_t *len)
{
    *len = 0;
    if (!v->bat || off >= v->size) return 0;
    uint64_t end = (off / v->block + 1) * v->block;
    *len = (end < v->size ? end : v->size) - off;
    uint32_t st = (uint32_t)(vx_bat_get(v, vx_bat_index(v, (uint32_t)(off / v->block))) & 7);
    return v->has_parent ? !vx_inherits(v, st) : st == VX_FULL;
}
/* The first change of this open: a new file write GUID (and, unless
 * VHDX_KEEP_DATA_GUID, data write GUID: a child made on this disk sees it
 * changed) and a new log, in both headers. */
static int vx_session(Vhdx *v)
{
    if (v->session) return 1;
    if (!v->rw) return vx_fail(v, "it is open read-only");
    uint8_t g[48];
    if (!v->io.random(g, sizeof g)) return vx_fail(v, "no random numbers from the host");
    if (vx_zero16(g + 32)) g[32] = 1;
    if (!vx_hdr_put2(v, g, v->flags & VHDX_KEEP_DATA_GUID ? NULL : g + 16, g + 32)) return 0;
    memcpy(v->log_guid, g + 32, 16);
    v->log_seq = 1;
    v->log_pos = 0;
    v->session = 1;
    return 1;
}
#define VX_LOG_PAGES 32   /* 4 KB pages in one entry of ours (the BAT's, a relink's, a resize's) */
/* What a failed vx_log_pages() left: its pages as they were, then its entry
 * made invalid. Until that worked nothing else is written: a later entry
 * would leave this one to be replayed over newer pages. (The host stopping
 * here is fine: the entry replays whole, on the file it was made for.) */
static int vx_settle(Vhdx *v)
{
    if (!v->undo.n) return 1;
    static const uint8_t z[VX_SECTOR];
    int ok = 1;
    for (uint32_t i = 0; ok && i < v->undo.n; i++) ok = v->io.pwrite(v->io.ctx, v->undo.at[i], v->undo.was + (size_t)i * VX_SECTOR, VX_SECTOR);
    ok = ok && v->io.flush(v->io.ctx) && v->io.pwrite(v->io.ctx, v->undo.ent, z, VX_SECTOR) && v->io.flush(v->io.ctx);
    if (!ok) return vx_fail(v, "cannot write its metadata or BAT");
    v->undo.n = 0;
    free(v->undo.was);
    v->undo.was = NULL;
    return 1;
}
/* n 4 KB pages of the file (pages[i] for at[i]) through the log, as one
 * entry: the entry written and flushed, then the pages in place and
 * flushed, then the entry made invalid and flushed. 0 = failed: the pages
 * are as they were (or will be: vx_settle()). */
static int vx_log_pages(Vhdx *v, uint32_t n, const uint64_t *at, const uint8_t *pages)
{
    if (!n || n > VX_LOG_PAGES) return vx_fail(v, "internal: %u pages in one log entry", n);
    if (!vx_settle(v)) return 0;
    uint32_t len = (n + 1) * VX_SECTOR;
    uint8_t *e = (uint8_t *)calloc(1, len), *was = (uint8_t *)malloc((size_t)n * VX_SECTOR);
    if (!e || !was) { free(e); free(was); return vx_fail(v, "out of memory"); }
    for (uint32_t i = 0; i < n; i++)
        if (!v->io.pread(v->io.ctx, at[i], was + (size_t)i * VX_SECTOR, VX_SECTOR)) { free(e); free(was); return vx_fail(v, "cannot read its metadata or BAT"); }
    uint64_t seq = v->log_seq;
    if ((uint64_t)v->log_pos + len > v->log_len) v->log_pos = 0;
    memcpy(e, "loge", 4);
    vx_put32(e + 8, len);
    vx_put32(e + 12, v->log_pos);     /* the tail: every older entry is applied and flushed */
    vx_put64(e + 16, seq);
    vx_put32(e + 24, n);
    memcpy(e + 32, v->log_guid, 16);
    vx_put64(e + 48, v->fsize);       /* FlushedFileOffset */
    vx_put64(e + 56, v->fsize);       /* LastFileOffset */
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *page = pages + (size_t)i * VX_SECTOR;
        uint8_t *d = e + 64 + 32 * i, *s = e + (size_t)(i + 1) * VX_SECTOR;
        memcpy(d, "desc", 4);
        memcpy(d + 4, page + VX_SECTOR - 4, 4);
        memcpy(d + 8, page, 8);
        vx_put64(d + 16, at[i]);
        vx_put64(d + 24, seq);
        memcpy(s, "data", 4);
        vx_put32(s + 4, (uint32_t)(seq >> 32));
        memcpy(s + 8, page + 8, VX_SECTOR - 12);
        vx_put32(s + VX_SECTOR - 4, (uint32_t)seq);
    }
    vx_put32(e + 4, vhdx_crc32c(0, e, len));
    int ok = v->io.pwrite(v->io.ctx, v->log_off + v->log_pos, e, len) && v->io.flush(v->io.ctx);
    if (!ok) { free(e); free(was); return vx_fail(v, "cannot write its log"); }   /* (the next entry goes over it) */
    uint64_t ent = v->log_off + v->log_pos;
    v->log_pos += len;
    v->log_seq++;
    for (uint32_t i = 0; ok && i < n; i++) ok = v->io.pwrite(v->io.ctx, at[i], pages + (size_t)i * VX_SECTOR, VX_SECTOR);
    ok = ok && v->io.flush(v->io.ctx);
    /* applied and flushed: the entry is no longer needed, and is made
     * invalid, so the log is empty again even if vslop never closes the file
     * (it ends with the process): read-only openers need no replay */
    memset(e, 0, VX_SECTOR);
    ok = ok && v->io.pwrite(v->io.ctx, ent, e, VX_SECTOR) && v->io.flush(v->io.ctx);
    free(e);
    if (ok) { free(was); return 1; }
    v->undo.n = n;
    v->undo.ent = ent;
    memcpy(v->undo.at, at, n * sizeof *at);
    v->undo.was = was;
    vx_settle(v);
    return vx_fail(v, "cannot write its metadata or BAT");
}
/* BAT entry i becomes val (through the log) */
static int vx_bat_set(Vhdx *v, uint32_t i, uint64_t val)
{
    size_t pg = (size_t)i * 8 / VX_SECTOR * VX_SECTOR;
    uint8_t page[VX_SECTOR];
    memcpy(page, v->bat + pg, VX_SECTOR);
    vx_put64(page + (size_t)i * 8 - pg, val);
    uint64_t at = v->bat_off + pg;
    if (!vx_log_pages(v, 1, &at, page)) return 0;
    memcpy(v->bat + pg, page, VX_SECTOR);
    return 1;
}
static int vx_all_zero(const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) if (p[i]) return 0;
    return 1;
}
#define VX_PIECE VHDX_MB
/* Block b's whole contents written at base (its data, need bytes) with
 * [in, in + k) from p and the rest as the block reads now (st: its state;
 * base0: its old data, a partly present block's). Zeros are not written:
 * a new block's bytes read as zeros already (resize). */
static int vx_fill(Vhdx *v, uint32_t b, uint32_t st, uint64_t base0, uint64_t base, uint32_t in, const uint8_t *p, uint32_t k, uint64_t need)
{
    uint8_t *buf = NULL;
    uint64_t blk = (uint64_t)b * v->block;
    int fresh = base != base0;   /* a new place: unwritten bytes are zeros */
    int ok = 1;
    for (uint64_t a = 0; ok && a < need; a += VX_PIECE) {
        uint32_t m = (uint32_t)(need - a < VX_PIECE ? need - a : VX_PIECE);
        if (a >= in && a + m <= (uint64_t)in + k) {   /* all new data */
            ok = v->io.pwrite(v->io.ctx, base + a, p + (a - in), m) || vx_fail(v, "cannot write it");
            continue;
        }
        if (!buf && !(buf = (uint8_t *)malloc(VX_PIECE))) return vx_fail(v, "out of memory");
        if (st == VX_PARTIAL) ok = vx_read_partial(v, blk + a, buf, m, base0);
        else if (vx_inherits(v, st)) ok = vx_parent_read(v, blk + a, buf, m);
        else memset(buf, 0, m);
        uint64_t lo = a > in ? a : in, hi = a + m < (uint64_t)in + k ? a + m : (uint64_t)in + k;
        if (ok && lo < hi) memcpy(buf + (lo - a), p + (lo - in), (size_t)(hi - lo));
        if (ok && (!fresh || !vx_all_zero(buf, m))) ok = v->io.pwrite(v->io.ctx, base + a, buf, m) || vx_fail(v, "cannot write it");
    }
    free(buf);
    return ok;
}
/* block b (state st, entry e) gets all its data in this file: a new place
 * at the end (or, partly present, its own), holding [in, in + k) of p and
 * the rest as it read before; flushed; then its BAT entry, through the log */
static int vx_alloc_write(Vhdx *v, uint32_t b, uint64_t e, const uint8_t *p, uint32_t in, uint32_t k)
{
    uint32_t st = (uint32_t)(e & 7);
    uint64_t need = vx_block_need(v, b), base = e & VX_OFF_MASK;
    if (st != VX_PARTIAL) {
        base = (v->fsize + VHDX_MB - 1) / VHDX_MB * VHDX_MB;
        if (base > VHDX_FILE_MAX - v->block) return vx_fail(v, "the file is as large as it may be");
        if (!v->io.resize(v->io.ctx, base + v->block)) return vx_fail(v, "cannot grow it (is the drive full?)");
        v->fsize = base + v->block;
    }
    if (!vx_fill(v, b, st, e & VX_OFF_MASK, base, in, p, k, need)) return 0;
    if (!v->io.flush(v->io.ctx)) return vx_fail(v, "cannot write it");
    return vx_bat_set(v, vx_bat_index(v, b), base | VX_FULL);
}
int vhdx_write(Vhdx *v, uint64_t off, const void *buf, uint32_t n)
{
    if (!vx_range_ok(v, off, n) || !vx_session(v) || !vx_settle(v)) return 0;
    const uint8_t *p = (const uint8_t *)buf;
    while (n) {
        uint32_t b = (uint32_t)(off / v->block), in = (uint32_t)(off % v->block);
        uint32_t k = v->block - in < n ? v->block - in : n;
        uint64_t e = vx_bat_get(v, vx_bat_index(v, b));
        if ((e & 7) == VX_FULL) {
            if (!v->io.pwrite(v->io.ctx, (e & VX_OFF_MASK) + in, p, k)) return vx_fail(v, "cannot write it");
        } else if (!vx_alloc_write(v, b, e, p, in, k)) {
            return 0;
        }
        p += k; off += k; n -= k;
    }
    return 1;
}

/* ------------------------------------------------------------ the parent */
int vhdx_parent(const Vhdx *v, VhdxParent *p)
{
    if (!v->has_parent) { memset(p, 0, sizeof *p); return 0; }
    *p = v->par;
    return 1;
}
void vhdx_set_parent(Vhdx *v, VhdxParentRead rd, void *ctx)
{
    v->prd = rd;
    v->pctx = ctx;
}
int vhdx_relink(Vhdx *v, const uint8_t linkage[16], const char *rel, const char *abs)
{
    if (!v->has_parent) return vx_fail(v, "it is not a differencing disk");
    if (!v->rw) return vx_fail(v, "it is open read-only");
    /* the room the item has: up to the next item, or the region's end */
    uint8_t *t = (uint8_t *)malloc(VX_META_TABLE), *item = t ? (uint8_t *)malloc(VHDX_LOCATOR_MAX + VX_SECTOR) : NULL;
    int ok = 0;
    if (!item) { free(t); return vx_fail(v, "out of memory"); }
    if (!v->io.pread(v->io.ctx, v->meta_off, t, VX_META_TABLE)) { vx_fail(v, "cannot read its metadata"); goto done; }
    uint32_t room = v->meta_len - v->par_off, cnt = vx_le16(t + 10), len = 0;
    for (uint32_t i = 0; i < cnt && i < VHDX_TABLE_ENTRIES; i++) {
        uint32_t o = vx_le32(t + 32 + 32 * i + 16), l = vx_le32(t + 32 + 32 * i + 20);
        if (l && o > v->par_off && o - v->par_off < room) room = o - v->par_off;
    }
    if (room > VHDX_LOCATOR_MAX) room = VHDX_LOCATOR_MAX;
    if (!vx_locator_build(linkage, rel, abs, item, &len)) { vx_fail(v, "the new parent's path cannot be written into a VHDX"); goto done; }
    if (len > room) { vx_fail(v, "the new parent's path does not fit its parent locator (%u of %u bytes)", len, room); goto done; }
    /* the pages: the table's page with the entry, the item's pages (read
     * first: other items may share them) */
    uint64_t at[VX_LOG_PAGES];
    static uint8_t pages[VX_LOG_PAGES * VX_SECTOR];
    uint64_t ent = v->meta_off + 32 + 32 * (uint64_t)v->par_ent, ipos = v->meta_off + v->par_off;
    uint32_t span = v->par_len > len ? v->par_len : len;   /* the old item's bytes are cleared too */
    uint64_t p0 = ipos / VX_SECTOR * VX_SECTOR, p1 = (ipos + span + VX_SECTOR - 1) / VX_SECTOR * VX_SECTOR;
    uint32_t np = (uint32_t)((p1 - p0) / VX_SECTOR);
    uint64_t tp = ent / VX_SECTOR * VX_SECTOR;
    int tin = tp >= p0 && tp < p1;   /* the entry's page among the item's */
    if (np + !tin > VX_LOG_PAGES) { vx_fail(v, "its parent locator is too large to rewrite"); goto done; }
    if (!vx_session(v)) goto done;
    if (!v->io.pread(v->io.ctx, p0, pages, np * VX_SECTOR)) { vx_fail(v, "cannot read its metadata"); goto done; }
    memset(pages + (ipos - p0), 0, span);
    memcpy(pages + (ipos - p0), item, len);
    for (uint32_t i = 0; i < np; i++) at[i] = p0 + (uint64_t)i * VX_SECTOR;
    uint8_t *tpage = tin ? pages + (tp - p0) : pages + (size_t)np * VX_SECTOR;
    if (!tin) { memcpy(tpage, t + (tp - v->meta_off), VX_SECTOR); at[np++] = tp; }
    vx_put32(tpage + (ent - tp) + 20, len);
    if (!vx_log_pages(v, np, at, pages)) goto done;
    v->par_len = len;
    VhdxParent np2;
    memset(&np2, 0, sizeof np2);
    memcpy(np2.linkage, linkage, 16);
    snprintf(np2.rel, sizeof np2.rel, "%s", rel ? rel : "");
    snprintf(np2.abs, sizeof np2.abs, "%s", abs ? abs : "");
    v->par = np2;
    ok = 1;
done:
    free(t);
    free(item);
    return ok;
}

/* ------------------------------------------------------------ growing */
/* n bytes of the file at off, not in use yet, become p's (NULL: zeros);
 * written only where they differ */
static int vx_put_free(Vhdx *v, uint64_t off, const uint8_t *p, uint64_t n)
{
    uint8_t *b = (uint8_t *)malloc(2 * 65536);
    if (!b) return vx_fail(v, "out of memory");
    int ok = 1;
    for (uint64_t a = 0; ok && a < n; a += 65536) {
        uint32_t k = (uint32_t)(n - a < 65536 ? n - a : 65536);
        if (p) memcpy(b, p + a, k); else memset(b, 0, k);
        ok = v->io.pread(v->io.ctx, off + a, b + 65536, k) &&
             (!memcmp(b, b + 65536, k) || v->io.pwrite(v->io.ctx, off + a, b, k));
    }
    free(b);
    return ok || vx_fail(v, "cannot write it");
}
static int vx_extend(Vhdx *v, uint64_t size)
{
    if (size > VHDX_FILE_MAX) return vx_fail(v, "the file would be larger than it may be");
    if (!v->io.resize(v->io.ctx, size)) return vx_fail(v, "cannot grow it (is the drive full?)");
    v->fsize = size;
    return 1;
}
/* The last block when the disk ends inside it and the file holds it: its
 * room up to the block's end is this block's alone (a file may end with a
 * block cut short), and what lies past the disk's old end is zeros. */
static int vx_last_block(Vhdx *v)
{
    uint32_t in = (uint32_t)(v->size % v->block), b = v->nblocks - 1;
    uint64_t e = vx_bat_get(v, vx_bat_index(v, b)), base = e & VX_OFF_MASK, had = vx_block_need(v, b);
    if (!in || (e & 7) != VX_FULL) return 1;
    if (had < v->block) {
        uint64_t from = base + had, len = v->block - had;
        int taken = vx_in_structs(v, from, len);
        for (uint32_t i = 0; i < v->nbat && !taken; i++) {
            uint64_t x = vx_bat_get(v, i);
            int sb = (i + 1) % (v->chunk + 1) == 0;
            if (i == vx_bat_index(v, b) || (x & 7) != VX_FULL) continue;   /* (VX_SB_PRESENT is the same number) */
            taken = vx_overlap(from, len, x & VX_OFF_MASK, sb ? VHDX_MB : v->block);
        }
        if (taken) return vx_fail(v, "its last block is cut short with other data behind it (vslop clone makes a copy that can grow)");
        if (base + v->block > v->fsize && !vx_extend(v, base + v->block)) return 0;
    }
    return vx_put_free(v, base + in, NULL, v->block - in);
}
/* The pages of the one log entry that makes the new layout count: the disk
 * size item, and (bat_off not 0) the BAT's place in both region tables. */
typedef struct { uint32_t n; uint64_t at[VX_LOG_PAGES]; uint8_t *p; } VxPages;
static int vx_page_put(Vhdx *v, VxPages *g, uint64_t off, const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint64_t pg = (off + i) / VX_SECTOR * VX_SECTOR;
        uint32_t k = 0;
        while (k < g->n && g->at[k] != pg) k++;
        if (k == g->n) {
            if (k == VX_LOG_PAGES || !v->io.pread(v->io.ctx, pg, g->p + (size_t)k * VX_SECTOR, VX_SECTOR)) return vx_fail(v, "cannot read its metadata");
            g->at[g->n++] = pg;
        }
        g->p[(size_t)k * VX_SECTOR + (size_t)(off + i - pg)] = b[i];
    }
    return 1;
}
static int vx_page_regions(Vhdx *v, VxPages *g, uint64_t bat_off, uint32_t bat_len)
{
    uint8_t *t = (uint8_t *)malloc(2 * VX_RT_LEN), *u = t ? t + VX_RT_LEN : NULL;
    if (!t) return vx_fail(v, "out of memory");
    int ok = 0, used = -1;
    for (int i = 0; i < 2 && used < 0; i++)   /* the one the open took: the first valid one */
        if (v->io.pread(v->io.ctx, i ? VX_RT2 : VX_RT1, t, VX_RT_LEN) && !memcmp(t, "regi", 4) && vx_le32(t + 4) == vx_crc_skip(t, VX_RT_LEN, 4)) used = i;
    uint32_t cnt = used < 0 ? 0 : vx_le32(t + 8), ent = 0;
    for (uint32_t i = 0; i < cnt && i < VHDX_TABLE_ENTRIES && !ent; i++) if (!memcmp(t + 16 + 32 * i, vx_g_bat, 16)) ent = 16 + 32 * i;
    if (!ent) { vx_fail(v, "its region tables have changed since it was opened"); goto done; }
    /* the other one the same first (a damaged copy is not used; one that is only different comes second) */
    if (!v->io.pread(v->io.ctx, used ? VX_RT1 : VX_RT2, u, VX_RT_LEN)) { vx_fail(v, "cannot read its region tables"); goto done; }
    if (memcmp(t, u, VX_RT_LEN) && (!v->io.pwrite(v->io.ctx, used ? VX_RT1 : VX_RT2, t, VX_RT_LEN) || !v->io.flush(v->io.ctx)))
        { vx_fail(v, "cannot write its region tables"); goto done; }
    vx_put64(t + ent + 16, bat_off);
    vx_put32(t + ent + 24, bat_len);
    vx_put32(t + 4, 0);
    vx_put32(t + 4, vhdx_crc32c(0, t, VX_RT_LEN));
    for (int i = 0; i < 2; i++) {
        uint64_t rt = i ? VX_RT2 : VX_RT1;
        if (!vx_page_put(v, g, rt + 4, t + 4, 4) || !vx_page_put(v, g, rt + ent + 16, t + ent + 16, 12)) goto done;
    }
    ok = 1;
done:
    free(t);
    return ok;
}
int vhdx_grow(Vhdx *v, uint64_t size)
{
    if (!v->rw) return vx_fail(v, "it is open read-only");
    if (v->has_parent) return vx_fail(v, "it is a differencing disk (a snapshot or linked clone of another VHDX)");
    if (size < v->size) return vx_fail(v, "a disk is made larger, never smaller");
    if (size > VHDX_SIZE_MAX || size % v->lss) return vx_fail(v, "a VHDX holds at most 64 TB, in whole sectors");
    if (size == v->size) return 1;
    uint64_t nb = (size + v->block - 1) / v->block, nbat = nb + (nb - 1) / v->chunk;
    if (nbat > VHDX_BAT_MAX) return vx_fail(v, "its blocks are too small for that size (vslop clone makes a copy with larger ones)");
    size_t bytes = (size_t)((nbat * 8 + VX_SECTOR - 1) / VX_SECTOR * VX_SECTOR);
    uint64_t bat_off = v->bat_off, bat_len = v->bat_len, was = v->fsize;
    int moved = nbat * 8 > v->bat_len, committing = 0, ok = 0;
    VxPages g;
    g.n = 0;
    g.p = (uint8_t *)malloc(VX_LOG_PAGES * VX_SECTOR);
    uint8_t *bat = (uint8_t *)calloc(1, bytes), sz[8];
    if (!g.p || !bat) { vx_fail(v, "out of memory"); goto done; }
    memcpy(bat, v->bat, (size_t)v->nbat * 8);
    if (!vx_session(v) || !vx_settle(v) || !vx_last_block(v)) goto done;
    uint64_t end = (v->fsize + VHDX_MB - 1) / VHDX_MB * VHDX_MB;
    if (moved) {   /* a bigger BAT: a new region at the end of the file */
        bat_off = end;
        bat_len = (nbat * 8 + VHDX_MB - 1) / VHDX_MB * VHDX_MB;
        end += bat_len;
    }
    if (v->fixed) {   /* every block of a fixed disk is in the file */
        for (uint64_t b = v->nblocks; b < nb; b++, end += v->block) {
            if (end > VHDX_FILE_MAX) { vx_fail(v, "the file would be larger than it may be"); goto done; }
            vx_put64(bat + (size_t)(b + b / v->chunk) * 8, end | VX_FULL);
        }
    }
    if (end > v->fsize && !vx_extend(v, end)) goto done;
    /* the BAT's entries the old disk does not count, or all of the new region */
    size_t from = moved ? 0 : (size_t)v->nbat * 8;
    if (!vx_put_free(v, bat_off + from, bat + from, bytes - from)) goto done;
    if (!v->io.flush(v->io.ctx)) { vx_fail(v, "cannot write it"); goto done; }
    if (moved && !vx_page_regions(v, &g, bat_off, (uint32_t)bat_len)) goto done;
    vx_put64(sz, size);
    if (!vx_page_put(v, &g, v->meta_off + v->vsize_off, sz, 8)) goto done;
    committing = 1;
    if (!vx_log_pages(v, g.n, g.at, g.p)) goto done;
    free(v->bat);
    v->bat = bat;
    bat = NULL;
    v->bat_bytes = bytes;
    v->bat_off = bat_off;
    v->bat_len = (uint32_t)bat_len;
    v->nbat = (uint32_t)nbat;
    v->nblocks = (uint32_t)nb;
    v->size = size;
    ok = 1;
done:
    /* nothing refers to the room taken - unless a log entry may */
    if (!ok && !committing && v->fsize > was && v->io.resize(v->io.ctx, was)) v->fsize = was;
    free(bat);
    free(g.p);
    return ok;
}

/* ------------------------------------------------------------ a new file */
static void vx_region_entry(uint8_t *r, const uint8_t guid[16], uint64_t off, uint32_t len)
{
    memcpy(r, guid, 16);
    vx_put64(r + 16, off);
    vx_put32(r + 24, len);
    vx_put32(r + 28, 1);   /* required */
}
static void vx_meta_entry(uint8_t *m, const uint8_t guid[16], uint32_t off, uint32_t len, uint32_t flags)
{
    memcpy(m, guid, 16);
    vx_put32(m + 16, off);
    vx_put32(m + 20, len);
    vx_put32(m + 24, flags);
}
/* a new file: loc (len bytes) the parent locator of a differencing one, else NULL */
static int vx_build(uint64_t size, uint32_t block, const uint8_t *loc, uint32_t loclen, const uint8_t *page83,
                    int (*random)(void *p, size_t n), uint8_t **out, size_t *n, char *err, size_t errn)
{
    *out = NULL;
    *n = 0;
    if (!block) block = loc ? VHDX_DIFF_BLOCK : VHDX_BLOCK_DEFAULT;
    if (block < VHDX_MB || block > (256u << 20) || (block & (block - 1)))
        return snprintf(err, errn, "a VHDX block is 1 MB to 256 MB, a power of two"), 0;
    if (size < VHDX_MB || size > VHDX_SIZE_MAX || size % 512)
        return snprintf(err, errn, "a VHDX disk is 1 MB to 64 TB in whole 512-byte sectors, not %llu bytes", (unsigned long long)size), 0;
    uint64_t chunk = ((uint64_t)1 << 23) * 512 / block, nb = (size + block - 1) / block;
    uint64_t nbat = loc ? (nb + chunk - 1) / chunk * (chunk + 1) : nb + (nb - 1) / chunk;
    if (nbat > VHDX_BAT_MAX) return snprintf(err, errn, "too many blocks for a VHDX: a larger block size"), 0;
    const uint64_t log_off = VHDX_MB, meta_off = 2 * VHDX_MB, bat_off = 3 * VHDX_MB;
    uint64_t bat_len = (nbat * 8 + VHDX_MB - 1) / VHDX_MB * VHDX_MB, total = bat_off + bat_len;
    uint8_t g[48];
    if (!random(g, sizeof g)) return snprintf(err, errn, "no random numbers from the host"), 0;
    if (page83) memcpy(g + 32, page83, 16);
    uint8_t *f = (uint8_t *)calloc(1, (size_t)total);
    if (!f) return snprintf(err, errn, "out of memory"), 0;
    memcpy(f, "vhdxfile", 8);
    static const char creator[] = "vslop";
    for (size_t i = 0; i < sizeof creator - 1; i++) vx_put16(f + 8 + 2 * i, (uint16_t)creator[i]);
    for (int i = 0; i < 2; i++) {
        uint8_t *h = f + (i ? VX_HDR2 : VX_HDR1);
        memcpy(h, "head", 4);
        vx_put64(h + 8, (uint64_t)i + 1);
        memcpy(h + 16, g, 16);          /* FileWriteGuid */
        memcpy(h + 32, g + 16, 16);     /* DataWriteGuid; LogGuid zero: no log */
        vx_put16(h + 64, 0);
        vx_put16(h + 66, 1);
        vx_put32(h + 68, VHDX_MB);
        vx_put64(h + 72, log_off);
        vx_put32(h + 4, vhdx_crc32c(0, h, VX_SECTOR));
    }
    for (int i = 0; i < 2; i++) {
        uint8_t *t = f + (i ? VX_RT2 : VX_RT1);
        memcpy(t, "regi", 4);
        vx_put32(t + 8, 2);
        vx_region_entry(t + 16, vx_g_bat, bat_off, (uint32_t)bat_len);
        vx_region_entry(t + 48, vx_g_meta, meta_off, VHDX_MB);
        vx_put32(t + 4, vhdx_crc32c(0, t, VX_RT_LEN));
    }
    uint8_t *m = f + meta_off;
    memcpy(m, "metadata", 8);
    vx_put16(m + 10, loc ? 6 : 5);
    const uint32_t vd = 2 | 4, rq = 4;   /* IsVirtualDisk, IsRequired */
    vx_meta_entry(m + 32, vx_g_fparam, VX_META_TABLE, 8, rq);
    vx_meta_entry(m + 64, vx_g_vsize, VX_META_TABLE + 8, 8, vd);
    vx_meta_entry(m + 96, vx_g_page83, VX_META_TABLE + 16, 16, vd);
    vx_meta_entry(m + 128, vx_g_lss, VX_META_TABLE + 32, 4, vd);
    vx_meta_entry(m + 160, vx_g_pss, VX_META_TABLE + 36, 4, vd);
    uint8_t *val = m + VX_META_TABLE;
    vx_put32(val, block);               /* file parameters: dynamic; HasParent for a differencing disk */
    vx_put32(val + 4, loc ? 2u : 0u);
    vx_put64(val + 8, size);
    memcpy(val + 16, g + 32, 16);       /* page 83 data */
    vx_put32(val + 32, 512);
    vx_put32(val + 36, 4096);
    if (loc) {   /* the locator in its own 64 KB, so a relink has room */
        vx_meta_entry(m + 192, vx_g_parent, 2 * VX_META_TABLE, loclen, rq);
        memcpy(m + 2 * VX_META_TABLE, loc, loclen);
    }
    *out = f;                           /* the log and the BAT: zeros (empty; no block present) */
    *n = (size_t)total;
    return 1;
}
int vhdx_build(uint64_t size, uint32_t block, int (*random)(void *p, size_t n), uint8_t **out, size_t *n, char *err, size_t errn)
{
    return vx_build(size, block, NULL, 0, NULL, random, out, n, err, errn);
}
int vhdx_build_diff(uint64_t size, uint32_t block, const uint8_t linkage[16], const char *rel, const char *abs,
                    const uint8_t page83[16], int (*random)(void *p, size_t n), uint8_t **out, size_t *n,
                    char *err, size_t errn)
{
    uint8_t *loc = (uint8_t *)malloc(VHDX_LOCATOR_MAX);
    uint32_t len = 0;
    if (!loc) return snprintf(err, errn, "out of memory"), 0;
    int ok = vx_locator_build(linkage, rel, abs, loc, &len) ||
             (snprintf(err, errn, "the parent's path cannot be written into a VHDX (at most %d characters, no control characters)", VHDX_PATH_UNITS), 0);
    ok = ok && vx_build(size, block, loc, len, page83, random, out, n, err, errn);
    free(loc);
    return ok;
}
