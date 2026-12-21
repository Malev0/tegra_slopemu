// SPDX-License-Identifier: ISC
// Section 9: firmware version (set:sys GetFirmwareVersion2, SwitchBrew: documented getter, no serial
// number) and the HOS version libounce reports. The "guessed getter" replies of our modules that are
// pure getters are collected in their own sections (spl 1/3/5 in 03, fsp-srv 1021 in 04, clkrst
// 3/5/6/8/10/11 in 07, pm:info 1/2 in 06). Commands whose side effects are unknown (spl 4, fsp-srv 800,
// clkrst manager 1 and 7 ...) are deliberately not sent: see README "Left out".
#include "dump.h"

void sec_misc(void) {
    const u32 hos = hosversionGet();
    flog("hosversionGet %u.%u.%u  isAtmosphere=%d\n", HOSVER_MAJOR(hos), HOSVER_MINOR(hos), HOSVER_MICRO(hos),
         (int)hosversionIsAtmosphere());
    count_ok();

    Service set;
    if (R_FAILED(smGetService(&set, "set:sys"))) { flog("set:sys unavailable\n"); count_fail(); return; }
    u8 buf[0x100];
    memset(buf, 0, sizeof(buf));
    SfDispatchParams p = {0};
    p.buffer_attrs.attr0 = SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_Out;
    p.buffers[0].ptr = buf;
    p.buffers[0].size = sizeof(buf);
    QReply rep;
    const Result rc = q_call("set:sys", &set, 4, "GetFirmwareVersion2", NULL, 0, p, &rep, 0);
    if (R_SUCCEEDED(rc)) {
        flog_hex("firmware version struct", buf, sizeof(buf));
        flog("platform \"%.32s\" version_hash \"%.40s\" display \"%.24s\" title \"%.32s\"\n", (const char*)buf + 0x08,
             (const char*)buf + 0x28, (const char*)buf + 0x68, (const char*)buf + 0x80);
        count_ok();
    } else count_fail();
    serviceClose(&set);
}
