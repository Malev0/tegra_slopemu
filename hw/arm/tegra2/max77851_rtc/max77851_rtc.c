/*
 * Maxim MAX77851 PMIC real-time clock (Switch 2, I2C address 0x68 on the
 * BPMP-owned bus).
 *
 * The register layout is inferred from the Switch 2 firmware's accesses and
 * matches the MAX77620/MAX77686 RTC family:
 *   0x00 RTCINT, 0x01 RTCINTM, 0x02 RTCCNTLM, 0x03 RTCCNTL (bit0 BCD,
 *   bit1 24-hour), 0x05 RTCUPDATE0 (bit0 UDR: commit the write buffer to the
 *   counter; bit1 RBUDR: latch the counter into the read buffer),
 *   0x06 RTCUPDATE1 (update-done flags), 0x07-0x0d time (sec, min, hour,
 *   day of week as a one-hot bit, month 1-12, year 0-99 from 2000, day of
 *   month 1-31), 0x0e-0x1b two alarms with the same layout. Anything else is
 *   plain register storage.
 *
 * Time counts from the host clock (QEMU's rtc clock, so -rtc base= applies);
 * a write through UDR moves it by an offset.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/cutils.h"
#include "qemu/bcd.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"
#include "migration/vmstate.h"
#include "sysemu/rtc.h"

#define TYPE_MAX77851_RTC "max77851-rtc"
OBJECT_DECLARE_SIMPLE_TYPE(Max77851RtcState, MAX77851_RTC)

#define REG_RTCCNTL     0x03
#define REG_RTCUPDATE0  0x05
#define REG_RTCUPDATE1  0x06
#define REG_SEC         0x07
#define REG_MIN         0x08
#define REG_HOUR        0x09
#define REG_DOW         0x0a
#define REG_MONTH       0x0b
#define REG_YEAR        0x0c
#define REG_DOM         0x0d

#define RTCCNTL_BCD     (1 << 0)
#define RTCCNTL_24H     (1 << 1)
#define UPDATE0_UDR     (1 << 0)
#define UPDATE0_RBUDR   (1 << 1)
#define UPDATE1_UDF     (1 << 1)
#define UPDATE1_RBUDF   (1 << 4)
#define HOUR_PM         (1 << 6)

struct Max77851RtcState {
    I2CSlave parent_obj;
    int32_t addr;
    /* Seconds added to the host clock. */
    int64_t offset;
    uint8_t regs[0x100];
};

static uint8_t rtc_to_reg(Max77851RtcState *s, int value)
{
    return (s->regs[REG_RTCCNTL] & RTCCNTL_BCD) ? to_bcd(value) : value;
}

static int rtc_from_reg(Max77851RtcState *s, uint8_t value)
{
    return (s->regs[REG_RTCCNTL] & RTCCNTL_BCD) ? from_bcd(value) : value;
}

static int64_t rtc_host_now(void)
{
    struct tm tm;

    qemu_get_timedate(&tm, 0);
    return mktimegm(&tm);
}

/* RBUDR: copy the counter into the time registers. */
static void rtc_latch(Max77851RtcState *s)
{
    time_t t = rtc_host_now() + s->offset;
    struct tm tm;
    int hour;

    gmtime_r(&t, &tm);
    hour = tm.tm_hour;

    s->regs[REG_SEC] = rtc_to_reg(s, tm.tm_sec);
    s->regs[REG_MIN] = rtc_to_reg(s, tm.tm_min);
    if (s->regs[REG_RTCCNTL] & RTCCNTL_24H) {
        s->regs[REG_HOUR] = rtc_to_reg(s, hour);
    } else {
        int h12 = hour % 12 ? hour % 12 : 12;
        s->regs[REG_HOUR] = rtc_to_reg(s, h12) | (hour >= 12 ? HOUR_PM : 0);
    }
    s->regs[REG_DOW] = 1 << tm.tm_wday;
    s->regs[REG_MONTH] = rtc_to_reg(s, tm.tm_mon + 1);
    s->regs[REG_YEAR] = rtc_to_reg(s, (tm.tm_year + 1900 - 2000) % 100);
    s->regs[REG_DOM] = rtc_to_reg(s, tm.tm_mday);
    s->regs[REG_RTCUPDATE1] |= UPDATE1_RBUDF;
}

/* UDR: set the counter from the time registers. */
static void rtc_commit(Max77851RtcState *s)
{
    struct tm tm = { 0 };
    uint8_t hour = s->regs[REG_HOUR];

    tm.tm_sec = rtc_from_reg(s, s->regs[REG_SEC] & 0x7f);
    tm.tm_min = rtc_from_reg(s, s->regs[REG_MIN] & 0x7f);
    if (s->regs[REG_RTCCNTL] & RTCCNTL_24H) {
        tm.tm_hour = rtc_from_reg(s, hour & 0x3f);
    } else {
        tm.tm_hour = rtc_from_reg(s, hour & 0x1f) % 12 + ((hour & HOUR_PM) ? 12 : 0);
    }
    tm.tm_mon = rtc_from_reg(s, s->regs[REG_MONTH] & 0x1f) - 1;
    tm.tm_year = rtc_from_reg(s, s->regs[REG_YEAR]) + 2000 - 1900;
    tm.tm_mday = rtc_from_reg(s, s->regs[REG_DOM] & 0x3f);

    if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31) {
        qemu_log_mask(LOG_GUEST_ERROR, "max77851-rtc: invalid date written (month %d, day %d)\n",
                      tm.tm_mon + 1, tm.tm_mday);
    } else {
        s->offset = mktimegm(&tm) - rtc_host_now();
    }
    s->regs[REG_RTCUPDATE1] |= UPDATE1_UDF;
}

static void rtc_write_reg(Max77851RtcState *s, uint8_t reg, uint8_t value)
{
    if (reg == REG_RTCUPDATE0) {
        /* The update bits are self-clearing commands. */
        if (value & UPDATE0_UDR) {
            rtc_commit(s);
        }
        if (value & UPDATE0_RBUDR) {
            rtc_latch(s);
        }
        s->regs[reg] = value & ~(UPDATE0_UDR | UPDATE0_RBUDR);
        return;
    }
    s->regs[reg] = value;
}

static int max77851_rtc_send(I2CSlave *i2c, uint8_t data)
{
    Max77851RtcState *s = MAX77851_RTC(i2c);

    if (s->addr < 0) {
        s->addr = data;
    } else {
        rtc_write_reg(s, s->addr, data);
        s->addr = (s->addr + 1) & 0xff;
    }
    return 0;
}

static uint8_t max77851_rtc_recv(I2CSlave *i2c)
{
    Max77851RtcState *s = MAX77851_RTC(i2c);
    uint8_t value;

    if (s->addr < 0) {
        s->addr = 0;
    }
    value = s->regs[s->addr];
    s->addr = (s->addr + 1) & 0xff;
    return value;
}

static int max77851_rtc_event(I2CSlave *i2c, enum i2c_event event)
{
    Max77851RtcState *s = MAX77851_RTC(i2c);

    if (event == I2C_START_SEND) {
        s->addr = -1;
    }
    return 0;
}

static void max77851_rtc_reset(DeviceState *dev)
{
    Max77851RtcState *s = MAX77851_RTC(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[REG_RTCCNTL] = RTCCNTL_24H;
    s->addr = -1;
    rtc_latch(s);
}

static const VMStateDescription vmstate_max77851_rtc = {
    .name = TYPE_MAX77851_RTC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Max77851RtcState),
        VMSTATE_INT32(addr, Max77851RtcState),
        VMSTATE_INT64(offset, Max77851RtcState),
        VMSTATE_UINT8_ARRAY(regs, Max77851RtcState, 0x100),
        VMSTATE_END_OF_LIST()
    }
};

static void max77851_rtc_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->reset = max77851_rtc_reset;
    dc->vmsd = &vmstate_max77851_rtc;
    sc->send = max77851_rtc_send;
    sc->recv = max77851_rtc_recv;
    sc->event = max77851_rtc_event;
}

static const TypeInfo max77851_rtc_info = {
    .name          = TYPE_MAX77851_RTC,
    .parent        = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Max77851RtcState),
    .class_init    = max77851_rtc_class_init,
};

static void max77851_rtc_register_types(void)
{
    type_register_static(&max77851_rtc_info);
}

type_init(max77851_rtc_register_types)
