// SPDX-License-Identifier: ISC
// Section 8: ncm content meta DB listing and lr program paths of SYSTEM titles.
// SwitchBrew (NCM_services): IContentManager 5 OpenContentMetaDatabase; IContentMetaDatabase 5 List,
// 6 GetLatestContentMetaKey; ILocationResolver 0 ResolveProgramPath. The page notes S2 changes only for
// the Redirect/Register commands (extra 0x10-byte input), which are not sent. List/Resolve layouts are
// from libnx-ounce (ncm.c, lr.c). Only keys with meta type < 0x80 (system meta types) are logged:
// installed games are not listed.
#include "dump.h"

typedef struct { u64 id; u32 version; u8 type; u8 install; u8 pad[2]; } Key;

void sec_ncm(void) {
    Service ncm, lr;
    QReply rep;
    set_step("ncm / lr");
    const bool have_ncm = R_SUCCEEDED(smGetService(&ncm, "ncm"));
    const bool have_lr = R_SUCCEEDED(smGetService(&lr, "lr"));
    flog("ncm %s, lr %s\n", have_ncm ? "open" : "unavailable", have_lr ? "open" : "unavailable");
    if (!have_ncm) { count_fail(); if (have_lr) serviceClose(&lr); return; }

    static Key keys[512];
    static const u8 storages[] = {1, 3, 4, 5};   // Host, BuiltInSystem, BuiltInUser, SdCard (SwitchBrew NcmStorageId)
    u32 resolved = 0;
    for (unsigned si = 0; si < sizeof(storages); si++) {
        const u8 st = storages[si];
        set_step("ncm OpenContentMetaDatabase");
        Service db = {0};
        SfDispatchParams p = {0};
        p.out_num_objects = 1;
        p.out_objects = &db;
        char label[40];
        snprintf(label, sizeof(label), "OpenContentMetaDatabase(%u)", st);
        Result rc = q_call("ncm", &ncm, 5, label, &st, 1, p, &rep, 0);
        if (R_FAILED(rc)) { count_skip(); continue; }

        struct { u8 meta_type, install_type, pad[6]; u64 id, id_min, id_max; } in =
            {0, 7, {0}, 0, 0, ~0ull};   // Unknown type / Unknown install type = no filter
        memset(keys, 0, sizeof(keys));
        SfDispatchParams pl = {0};
        pl.buffer_attrs.attr0 = SfBufferAttr_HipcMapAlias | SfBufferAttr_Out;
        pl.buffers[0].ptr = keys;
        pl.buffers[0].size = sizeof(keys);
        rc = q_call("ncm:db", &db, 5, "List", &in, sizeof(in), pl, &rep, 0);
        if (R_FAILED(rc) || rep.payload_len < 8) { count_fail(); serviceClose(&db); continue; }
        s32 total, written;
        memcpy(&total, rep.payload, 4);
        memcpy(&written, rep.payload + 4, 4);
        flog("storage %u: total %d written %d\n", st, total, written);
        dlog("ncm storage %u: %d metas\n", st, total);
        count_ok();

        Service res = {0};
        bool have_res = false;
        if (have_lr) {
            SfDispatchParams pr = {0};
            pr.out_num_objects = 1;
            pr.out_objects = &res;
            have_res = R_SUCCEEDED(q_call("lr", &lr, 0, "OpenLocationResolver", &st, 1, pr, &rep, 0));
        }
        for (s32 i = 0; i < written && i < 512; i++) {
            const Key* k = &keys[i];
            if (k->type >= 0x80) continue;   // applications, patches, add-ons: not logged
            flog("key id=0x%016lx version=%u type=0x%02x install=%u\n", k->id, k->version, k->type, k->install);
            if (have_res && k->type == 1 && resolved < 300) {   // SystemProgram
                char path[0x300];
                memset(path, 0, sizeof(path));
                SfDispatchParams pp = {0};
                pp.buffer_attrs.attr0 = SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize;
                pp.buffers[0].ptr = path;
                pp.buffers[0].size = sizeof(path);
                u64 tid = k->id;
                rc = q_call("lr:res", &res, 0, "ResolveProgramPath", &tid, 8, pp, &rep, 0);
                if (R_SUCCEEDED(rc)) { path[sizeof(path) - 1] = 0; flog("  path: %s\n", path); resolved++; }
            }
            beat();
        }
        if (have_res) serviceClose(&res);
        serviceClose(&db);
    }
    if (have_lr) serviceClose(&lr);
    serviceClose(&ncm);
    dlog("lr: %u program paths\n", resolved);
}
