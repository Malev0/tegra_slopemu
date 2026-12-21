// SPDX-License-Identifier: ISC
// Section 3: spl config items.
// SwitchBrew (SPL_services) / libnx-ounce: on Switch 2 the general interface is
//   0 GenerateRandomBytes  1 GetConfig(u32)->u64  2 (DeviceId bytes)  3 IsDevelopment
//   4 unknown u32          5 GetConfigWithBuffer(u32)->buffer
// The command numbers are documented; the VALUES of items 0..64 are not.
// Only 1, 3 and 5 are sent. 0 (random), 2 (device id), 4 (unknown) are NOT.
// ConfigItem 8 is the DeviceId (SwitchBrew: command 2 returns the first 0xD
// bytes of item 8): its value and bytes are never logged.
#include "dump.h"

#define DEVICE_ID_ITEM 8

static bool spl_open(Service* s, const char* name) {
    const Result rc = smGetService(s, name);
    flog("open %s: %s\n", name, result_str(rc));
    return R_SUCCEEDED(rc);
}

// A request the service rejects at the HIPC level closes the session: open a new
// one, or every later item would only report 2001-0123.
static bool reopen_if_closed(Service* s, const char* name, Result rc) {
    if (rc != MAKERESULT(Module_Kernel, KernelError_ConnectionClosed)) return true;
    serviceClose(s);
    return spl_open(s, name);
}

void sec_spl(void) {
    static const char* const names[] = {"spl:", "spl:mig", "spl:fs", "spl:es", "spl:ssl", "spl:da", "spl:nv", "spl:gc", "spl:ldn", "spl:lrp"};
    bool did_items = false;
    for (unsigned k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
        set_step(names[k]);
        Service s;
        if (!spl_open(&s, names[k])) { count_skip(); continue; }
        dlog("%s opened\n", names[k]);

        bool dev = false;
        QReply rep;
        Result rc = q_call("spl", &s, 3, "IsDevelopment", NULL, 0, (SfDispatchParams){0}, &rep, 0);
        if (R_SUCCEEDED(rc)) { count_ok(); dev = true; } else count_fail();
        (void)dev;

        if (!did_items) {
            for (u32 item = 0; item <= 64; item++) {
                const u32 mask = (item == DEVICE_ID_ITEM) ? Q_MASK_REPLY : 0;
                u32 in = item;
                rc = q_call("spl", &s, 1, "GetConfig", &in, sizeof(in), (SfDispatchParams){0}, &rep, mask);
                if (R_SUCCEEDED(rc) && rep.have_reply && rep.payload_len >= 8 && !mask) {
                    u64 v;
                    memcpy(&v, rep.payload, 8);
                    flog("GetConfig item %u = 0x%016lx\n", item, v);
                } else if (mask) {
                    flog("GetConfig item %u: value MASKED (DeviceId), rc %s\n", item, result_str(rc));
                }
                if (R_SUCCEEDED(rc)) count_ok(); else count_fail();
                if (!reopen_if_closed(&s, names[k], rc)) break;

                // The full-width value (SwitchBrew: GetConfig returns some items incompletely).
                u8 buf[0x100];
                memset(buf, 0, sizeof(buf));
                SfDispatchParams p = {0};
                p.buffer_attrs.attr0 = SfBufferAttr_HipcPointer | SfBufferAttr_Out;   // type 0xA
                p.buffers[0].ptr = buf;
                p.buffers[0].size = sizeof(buf);
                rc = q_call("spl", &s, 5, "GetConfigWithBuffer", &in, sizeof(in), p, &rep, mask);
                if (R_SUCCEEDED(rc) && !mask) {
                    size_t len = sizeof(buf);
                    while (len > 0 && buf[len - 1] == 0) len--;
                    char tag[48];
                    snprintf(tag, sizeof(tag), "GetConfigWithBuffer item %u buffer(trimmed)", item);
                    flog_hex(tag, buf, len);
                } else if (mask) {
                    flog("GetConfigWithBuffer item %u: MASKED\n", item);
                }
                if (R_SUCCEEDED(rc)) count_ok(); else count_fail();
                if (!reopen_if_closed(&s, names[k], rc)) break;
                beat();
            }
            did_items = true;
        } else {
            // Other interfaces: only check that GetConfig of one harmless item answers the same way.
            u32 in = 4;
            rc = q_call("spl", &s, 1, "GetConfig(4)", &in, sizeof(in), (SfDispatchParams){0}, &rep, 0);
            if (R_SUCCEEDED(rc)) count_ok(); else count_fail();
        }
        serviceClose(&s);
    }
    if (!did_items) dlog("no spl interface opened (sm access?)\n");
}
