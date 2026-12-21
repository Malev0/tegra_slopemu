// SPDX-License-Identifier: ISC
// Section 7: clkrst getters per device code. NEVER sends Set*/Enable/Disable/Assert/Deassert.
//
// SwitchBrew (PCV_services): IClkrstManager 0 OpenSession, 3 GetClkrstStateTable, 5 GetClkrstStateTableCount
// (S1 value 0x1A); IClkrstSession 6 GetModuleState, 8 GetClockRate, 10 GetPossibleClockRates
// (S2: only min and max rate), 11 GetDvfsTable. Session argument layouts are taken from libnx(-ounce)'s clkrst.c.
// Device codes: S1 modules are documented; the S2 codes (e.g. GPU 0x40000429, from our Ozone code) are not,
// so the sweep also covers 0x40000400..0x4000044f.
#include "dump.h"

static void probe_code(Service* mgr, u32 code) {
    Service sess = {0};
    QReply rep;
    u32 in[2] = {code, 3};
    SfDispatchParams p = {0};
    p.out_num_objects = 1;
    p.out_objects = &sess;
    Result rc = q_call("clkrst", mgr, 0, "OpenSession", in, 8, p, &rep, 0);
    if (R_FAILED(rc)) return;   // unknown device code: expected for most of the sweep
    count_ok();
    dlog("clkrst %08x: session ok\n", code);

    SfDispatchParams p0 = {0};
    rc = q_call("clkrst:session", &sess, 6, "GetModuleState", NULL, 0, p0, &rep, 0);
    (void)rc;
    rc = q_call("clkrst:session", &sess, 8, "GetClockRate", NULL, 0, p0, &rep, 0);
    if (R_SUCCEEDED(rc) && rep.payload_len >= 4) {
        u32 hz;
        memcpy(&hz, rep.payload, 4);
        flog("device %08x clock rate %u Hz\n", code, hz);
    }

    u32 rates[32] = {0};
    s32 maxc = 32;
    SfDispatchParams pr = {0};
    pr.buffer_attrs.attr0 = SfBufferAttr_Out | SfBufferAttr_HipcAutoSelect;
    pr.buffers[0].ptr = rates;
    pr.buffers[0].size = sizeof(rates);
    rc = q_call("clkrst:session", &sess, 10, "GetPossibleClockRates", &maxc, 4, pr, &rep, 0);
    if (R_SUCCEEDED(rc)) flog_hex("possible rates buffer (u32 LE)", rates, sizeof(rates));

    u32 drate[32] = {0}, dvolt[32] = {0};
    struct { s32 rc_, vc; } in2 = {32, 32};
    SfDispatchParams pd = {0};
    pd.buffer_attrs.attr0 = SfBufferAttr_Out | SfBufferAttr_HipcAutoSelect;
    pd.buffer_attrs.attr1 = SfBufferAttr_Out | SfBufferAttr_HipcAutoSelect;
    pd.buffers[0].ptr = drate;
    pd.buffers[0].size = sizeof(drate);
    pd.buffers[1].ptr = dvolt;
    pd.buffers[1].size = sizeof(dvolt);
    rc = q_call("clkrst:session", &sess, 11, "GetDvfsTable", &in2, sizeof(in2), pd, &rep, 0);
    if (R_SUCCEEDED(rc)) {
        flog_hex("dvfs rates buffer (u32 LE)", drate, sizeof(drate));
        flog_hex("dvfs voltages buffer (u32 LE)", dvolt, sizeof(dvolt));
    }
    serviceClose(&sess);
}

void sec_clkrst(void) {
    Service mgr;
    set_step("clkrst service");
    Result rc = smGetService(&mgr, "clkrst");
    flog("open clkrst: %s\n", result_str(rc));
    if (R_FAILED(rc)) { dlog("clkrst unavailable: %s\n", result_str(rc)); count_fail(); return; }

    QReply rep;
    SfDispatchParams p0 = {0};
    rc = q_call("clkrst", &mgr, 5, "GetClkrstStateTableCount", NULL, 0, p0, &rep, 0);
    s32 count = 0;
    if (R_SUCCEEDED(rc) && rep.payload_len >= 4) { memcpy(&count, rep.payload, 4); flog("state table count %d\n", count); count_ok(); }
    else count_fail();
    if (count > 0 && count <= 256) {
        static u8 table[256 * 16];
        memset(table, 0, sizeof(table));
        s32 maxc = count;
        SfDispatchParams pt = {0};
        pt.buffer_attrs.attr0 = SfBufferAttr_Out | SfBufferAttr_HipcAutoSelect;
        pt.buffers[0].ptr = table;
        pt.buffers[0].size = (size_t)count * 16;
        rc = q_call("clkrst", &mgr, 3, "GetClkrstStateTable", &maxc, 4, pt, &rep, 0);
        if (R_SUCCEEDED(rc)) { flog_hex("state table (entries of 16 bytes, layout unconfirmed)", table, (size_t)count * 16); count_ok(); }
        else count_fail();
    }

    set_step("device code sweep");
    for (u32 c = 0x40000001; c <= 0x4000005F; c++) probe_code(&mgr, c);
    probe_code(&mgr, 0x40000080);
    for (u32 c = 0x400000C9; c <= 0x400000CD; c++) probe_code(&mgr, c);
    for (u32 c = 0x40000400; c <= 0x4000044F; c++) { probe_code(&mgr, c); beat(); }
    serviceClose(&mgr);
}
