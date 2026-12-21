// SPDX-License-Identifier: ISC
// Section 4: fsp-srv getters, BIS storage sizes, GPT of the raw user area.
//
// SwitchBrew (Filesystem_services): the getters below exist (1021 GetFsVariant
// [23.0.0+]); their VALUES on Switch 2 are undocumented. IDeviceOperator
// commands 0-117 and 400-402 are documented as REMOVED on Switch 2, so the
// SD/MMC operator getters are not collected; command 800 (OpenStorageDeviceManager,
// S2) is undocumented and left out (see README).
//
// Command 640 is left out: the run of 2026-12-21 never got a reply to it.
//
// Left out on purpose: GetAndClear* (they clear), Open*FileSystem, calibration
// BIS partitions 27/28 (PRODINFO: secrets), any Write/SetSize/Flush.
#include "dump.h"

static Service* fsp(void) { return fsGetServiceSession(); }

static void guid_str(char* o, const u8* g) {
    // GPT mixed-endian GUID.
    snprintf(o, 40, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", g[3], g[2], g[1], g[0],
             g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

static Result storage_read(Service* st, u64 off, void* buf, u64 size) {
    if (size == 0 || size > 0x10000 || off > 0x100000) return raw_err_refused();   // hard cap: GPT area only
    struct { s64 offset; u64 size; } in = {(s64)off, size};
    SfDispatchParams p = {0};
    p.buffer_attrs.attr0 = SfBufferAttr_HipcMapAlias | SfBufferAttr_Out | SfBufferAttr_HipcMapTransferAllowsNonSecure;
    p.buffers[0].ptr = buf;
    p.buffers[0].size = size;
    return q_call("fsp-srv:IStorage", st, 0, "Read(GPT)", &in, sizeof(in), p, NULL, 0);
}

static void gpt(Service* st, s64 total_size) {
    alignas(0x1000) static u8 hdr[0x1000];
    alignas(0x1000) static u8 ents[0x10000];
    u32 ss = 0;
    const u32 cand[2] = {512, 4096};
    for (int i = 0; i < 2 && !ss; i++) {
        memset(hdr, 0, sizeof(hdr));
        if (R_SUCCEEDED(storage_read(st, cand[i], hdr, 0x60)) && memcmp(hdr, "EFI PART", 8) == 0) ss = cand[i];
    }
    if (!ss) {
        flog("BIS 20: no GPT signature at LBA1 (512 or 4096 byte sectors); first bytes at 0x200: ");
        flog_hex("sig", hdr, 16);
        dlog("GPT: not found on BIS 20\n");
        count_fail();
        return;
    }
    u64 first_usable, last_usable, ent_lba;
    u32 num, esz;
    memcpy(&first_usable, hdr + 0x28, 8);
    memcpy(&last_usable, hdr + 0x30, 8);
    memcpy(&ent_lba, hdr + 0x48, 8);
    memcpy(&num, hdr + 0x50, 4);
    memcpy(&esz, hdr + 0x54, 4);
    flog("GPT: sector size %u, first_usable %lu, last_usable %lu, entries at LBA %lu, count %u, entry size %u (disk GUID masked)\n",
         ss, first_usable, last_usable, ent_lba, num, esz);
    flog("GPT: storage size %ld bytes\n", total_size);
    if (esz < 128 || esz > 512 || !num || (u64)num * esz > sizeof(ents)) {
        flog("GPT: unsupported entry array geometry\n");
        count_fail();
        return;
    }
    const u64 bytes = (u64)num * esz;
    const u64 rd = (bytes + 0x1ff) & ~0x1ffull;
    memset(ents, 0, sizeof(ents));
    if (R_FAILED(storage_read(st, ent_lba * ss, ents, rd > sizeof(ents) ? sizeof(ents) : rd))) {
        count_fail();
        return;
    }
    u32 used = 0;
    for (u32 i = 0; i < num; i++) {
        u8* e = ents + (u64)i * esz;
        static const u8 zero[16] = {0};
        if (memcmp(e, zero, 16) == 0) continue;
        char tg[40];
        guid_str(tg, e);
        u64 f, l, at;
        memcpy(&f, e + 0x20, 8);
        memcpy(&l, e + 0x28, 8);
        memcpy(&at, e + 0x30, 8);
        char name[40] = {0};
        for (int c = 0; c < 36; c++) {
            const u16 ch = e[0x38 + c * 2] | (e[0x39 + c * 2] << 8);
            if (!ch) break;
            name[c] = ch < 0x80 ? (char)ch : '?';
        }
        flog("GPT entry %2u: name=\"%s\" type=%s first_lba=%lu last_lba=%lu size=%lu bytes attrs=0x%lx\n", i, name, tg,
             f, l, (l - f + 1) * ss, at);
        memset(e + 16, 0, 16);   // unique GUID masked in the raw copy below
        used++;
    }
    flog_hex("GPT entry array (non-empty entries, unique GUIDs zeroed)", ents, bytes > 0x4000 ? 0x4000 : bytes);
    dlog("GPT: %u partitions\n", used);
    count_ok();
}

void sec_fsp(void) {
    u8 u8v;
    u32 u32v[2];
    s64 s64v;
    QReply rep;

    set_step("fsp-srv getters");
    static const struct { u32 cmd; const char* name; } nullary[] = {
        {27, "IsExFatSupported"}, {631, "IsSdCardAccessible"},
        {1005, "GetGlobalAccessLogMode"}, {1011, "GetProgramIndexForAccessLog"}, {1021, "GetFsVariant"},
    };
    for (unsigned i = 0; i < sizeof(nullary) / sizeof(nullary[0]); i++) {
        const Result rc = q_call("fsp-srv", fsp(), nullary[i].cmd, nullary[i].name, NULL, 0, (SfDispatchParams){0}, &rep, 0);
        if (R_SUCCEEDED(rc)) {
            flog("%s: decoded %u payload bytes\n", nullary[i].name, rep.payload_len);
            count_ok();
        } else count_fail();
    }
    for (u32 t = 0; t < 4; t++) {
        const Result rc = q_call("fsp-srv", fsp(), 1012, "GetFsStackUsage", &t, 4, (SfDispatchParams){0}, &rep, 0);
        if (R_SUCCEEDED(rc)) count_ok(); else count_fail();
    }
    for (u8 sp = 0; sp < 5; sp++) {
        u8v = sp;
        const Result rc = q_call("fsp-srv", fsp(), 612, "GetFreeSpaceSizeForSaveData", &u8v, 1, (SfDispatchParams){0}, &rep, 0);
        if (R_SUCCEEDED(rc)) count_ok(); else count_fail();
    }
    (void)u32v; (void)s64v;

    set_step("BIS storage sizes");
    // Calibration partitions (27, 28) are never opened.
    static const u32 ids[] = {0, 10, 20, 21, 22, 23, 24, 25, 26, 29, 30, 31, 32, 33};
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        if (ids[i] == 27 || ids[i] == 28) continue;
        Service st = {0};
        u32 id = ids[i];
        SfDispatchParams p = {0};
        p.out_num_objects = 1;
        p.out_objects = &st;
        char label[32];
        snprintf(label, sizeof(label), "OpenBisStorage(%u)", id);
        Result rc = q_call("fsp-srv", fsp(), 12, label, &id, 4, p, &rep, 0);
        if (R_FAILED(rc)) { count_fail(); continue; }
        s64 size = 0;
        SfDispatchParams p2 = {0};
        rc = q_call("fsp-srv:IStorage", &st, 4, "GetSize", NULL, 0, p2, &rep, 0);
        if (R_SUCCEEDED(rc) && rep.payload_len >= 8) {
            memcpy(&size, rep.payload, 8);
            flog("BIS %u size = %ld bytes\n", id, size);
            dlog("BIS %u: %ld bytes\n", id, size);
            count_ok();
        } else count_fail();
        if (id == 20 && R_SUCCEEDED(rc)) {
            set_step("GPT of BIS 20 (read-only)");
            gpt(&st, size);
        }
        serviceClose(&st);
    }
}
