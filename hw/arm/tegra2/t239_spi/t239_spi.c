/*
 * NVIDIA T239 SPI controller (Tegra114-style register layout), PIO mode.
 *
 * Bus drives the controllers in PIO mode and polls TRANSFER_STATUS.RDY:
 * it fills the TX FIFO, writes COMMAND1 with PIO set, and waits. Transfers
 * here complete at once. DMA mode is not modelled (logged).
 *
 * Peripherals sit on the "spi" SSI bus and see one byte per ssi_transfer();
 * each chip select is a "cs" GPIO output, driven active low.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "t239_spi.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239SpiState, T239_SPI)

#define REG_COMMAND1      0x000
#define REG_COMMAND2      0x004
#define REG_TIMING1       0x008
#define REG_TIMING2       0x00c
#define REG_TRANS_STATUS  0x010
#define REG_FIFO_STATUS   0x014
#define REG_TX_DATA       0x018
#define REG_RX_DATA       0x01c
#define REG_DMA_CTL       0x020
#define REG_DMA_BLK       0x024
#define REG_TX_FIFO       0x108
#define REG_RX_FIFO       0x188
#define REG_INTR_MASK     0x18c

#define CMD1_BIT_LENGTH(v) (((v) & 0x1f) + 1)
#define CMD1_PACKED        (1u << 5)
#define CMD1_TX_EN         (1u << 11)
#define CMD1_RX_EN         (1u << 12)
#define CMD1_CS_SW_VAL     (1u << 20)
#define CMD1_CS_SW_HW      (1u << 21)
#define CMD1_CS_SEL(v)     (((v) >> 26) & 3)
#define CMD1_PIO           (1u << 31)

#define STATUS_RDY         (1u << 30)

#define FIFO_RX_EMPTY      (1u << 0)
#define FIFO_RX_FULL       (1u << 1)
#define FIFO_TX_EMPTY      (1u << 2)
#define FIFO_TX_FULL       (1u << 3)
#define FIFO_ERRORS        0x000001f0u
#define FIFO_TX_FLUSH      (1u << 14)
#define FIFO_RX_FLUSH      (1u << 15)

#define DMA_CTL_DMA        (1u << 31)
#define DMA_CTL_IE_TX      (1u << 28)
#define DMA_CTL_IE_RX      (1u << 29)

#define FIFO_DEPTH 64
#define NUM_CS     4

struct T239SpiState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    qemu_irq cs[NUM_CS];
    SSIBus *bus;

    uint32_t command1, command2, timing1, timing2;
    uint32_t trans_status, fifo_errors, dma_ctl, dma_blk, intr_mask;
    unsigned empty_logs;
    uint32_t misc[0x100];   /* registers this model does not interpret */

    uint32_t tx_fifo[FIFO_DEPTH];
    unsigned tx_head, tx_count;
    uint32_t rx_fifo[FIFO_DEPTH];
    unsigned rx_head, rx_count;

    bool cs_active[NUM_CS];
};

/*
 * The ready interrupt is enabled either the Tegra114 way (DMA_CTL IE_TX/IE_RX)
 * or through INTR_MASK: Bus's interrupt-driven PIO transfers write DMA_CTL = 0
 * and INTR_MASK = 0xde000200, leaving only RDY (bit 29) unmasked. INTR_MASK
 * resets with every source masked.
 */
#define INTR_MASK_RDY      (1u << 29)
#define INTR_MASK_ALL      (0x1fu << 25)

static void t239_spi_update_irq(T239SpiState *s)
{
    bool level = (s->trans_status & STATUS_RDY) &&
                 ((s->dma_ctl & (DMA_CTL_IE_TX | DMA_CTL_IE_RX)) ||
                  !(s->intr_mask & INTR_MASK_RDY));
    qemu_set_irq(s->irq, level);
}

static void t239_spi_set_cs(T239SpiState *s, unsigned cs, bool active)
{
    if (s->cs_active[cs] != active) {
        s->cs_active[cs] = active;
        qemu_set_irq(s->cs[cs], !active);    /* active low */
    }
}

static uint32_t t239_spi_tx_pop(T239SpiState *s)
{
    uint32_t v;

    if (s->tx_count == 0) {
        s->fifo_errors |= 1u << 6;   /* TX underflow */
        return 0;
    }
    v = s->tx_fifo[s->tx_head];
    s->tx_head = (s->tx_head + 1) % FIFO_DEPTH;
    s->tx_count--;
    return v;
}

static void t239_spi_rx_push(T239SpiState *s, uint32_t v)
{
    if (s->rx_count == FIFO_DEPTH) {
        s->fifo_errors |= 1u << 5;   /* RX overflow */
        return;
    }
    s->rx_fifo[(s->rx_head + s->rx_count) % FIFO_DEPTH] = v;
    s->rx_count++;
}

/* Shift one word of 'bits' bits out (MSB first, a byte at a time) and in. */
static uint32_t t239_spi_shift_word(T239SpiState *s, uint32_t out, unsigned bits)
{
    uint32_t in = 0;
    int shift;

    for (shift = ((bits + 7) / 8 - 1) * 8; shift >= 0; shift -= 8) {
        in = (in << 8) | (ssi_transfer(s->bus, (out >> shift) & 0xff) & 0xff);
    }
    return in;
}

static void t239_spi_transfer(T239SpiState *s)
{
    uint32_t cmd = s->command1;
    unsigned bits = CMD1_BIT_LENGTH(cmd);
    unsigned blocks = s->dma_blk + 1;
    unsigned cs = CMD1_CS_SEL(cmd);
    bool packed = (cmd & CMD1_PACKED) && (bits == 8 || bits == 16);
    unsigned per_word = packed ? 32 / bits : 1;
    uint32_t word_mask = bits >= 32 ? 0xffffffffu : (1u << bits) - 1;
    uint32_t tx_word = 0, rx_word = 0;
    uint32_t sent[8];
    unsigned i;

    if (s->dma_ctl & DMA_CTL_DMA) {
        qemu_log_mask(LOG_UNIMP, "t239-spi: DMA transfers are not modelled\n");
    }

    if (!(cmd & CMD1_CS_SW_HW)) {
        t239_spi_set_cs(s, cs, true);
    }

    for (i = 0; i < blocks; i++) {
        unsigned lane = i % per_word;
        uint32_t out = 0, in;

        if (cmd & CMD1_TX_EN) {
            if (lane == 0) {
                tx_word = t239_spi_tx_pop(s);
            }
            out = (tx_word >> (lane * bits)) & word_mask;
        }
        if (i < ARRAY_SIZE(sent)) {
            sent[i] = out;
        }
        in = t239_spi_shift_word(s, out, bits) & word_mask;
        if (cmd & CMD1_RX_EN) {
            rx_word |= in << (lane * bits);
            if (lane == per_word - 1 || i == blocks - 1) {
                t239_spi_rx_push(s, rx_word);
                rx_word = 0;
            }
        }
    }

    if (!(cmd & CMD1_CS_SW_HW)) {
        t239_spi_set_cs(s, cs, false);
    }

    if (QTAILQ_EMPTY(&BUS(s->bus)->children) && s->empty_logs < 8) {
        s->empty_logs++;
        /* No peripheral model yet: show what the driver sends. */
        qemu_log_mask(LOG_UNIMP, "t239-spi@%" HWADDR_PRIx ": cs%u %u x %u-bit%s%s%s%s"
                      " cmd1 0x%08x, nothing attached\n", s->mmio.addr, cs, blocks,
                      bits, packed ? " packed" : "", (cmd & CMD1_TX_EN) ? " tx" : "",
                      (cmd & CMD1_RX_EN) ? " rx" : "",
                      (s->dma_ctl & DMA_CTL_DMA) ? " dma" : "", cmd);
        if (cmd & CMD1_TX_EN) {
            qemu_log_mask(LOG_UNIMP, "t239-spi@%" HWADDR_PRIx ":   tx", s->mmio.addr);
            for (i = 0; i < MIN(blocks, ARRAY_SIZE(sent)); i++) {
                qemu_log_mask(LOG_UNIMP, " %0*x", (bits + 3) / 4, sent[i]);
            }
            qemu_log_mask(LOG_UNIMP, "%s\n", blocks > ARRAY_SIZE(sent) ? " ..." : "");
        }
    }

    s->command1 &= ~CMD1_PIO;
    s->trans_status = STATUS_RDY | (blocks & 0xffff);
    t239_spi_update_irq(s);
}

static uint32_t t239_spi_fifo_status(T239SpiState *s)
{
    uint32_t v = s->fifo_errors;

    if (s->rx_count == 0) {
        v |= FIFO_RX_EMPTY;
    }
    if (s->rx_count == FIFO_DEPTH) {
        v |= FIFO_RX_FULL;
    }
    if (s->tx_count == 0) {
        v |= FIFO_TX_EMPTY;
    }
    if (s->tx_count == FIFO_DEPTH) {
        v |= FIFO_TX_FULL;
    }
    v |= ((FIFO_DEPTH - s->tx_count) & 0x7f) << 16;
    v |= (s->rx_count & 0x7f) << 23;
    return v;
}

static uint64_t t239_spi_read(void *opaque, hwaddr offset, unsigned size)
{
    T239SpiState *s = opaque;
    uint32_t v;

    switch (offset) {
    case REG_COMMAND1:
        return s->command1;
    case REG_COMMAND2:
        return s->command2;
    case REG_TIMING1:
        return s->timing1;
    case REG_TIMING2:
        return s->timing2;
    case REG_TRANS_STATUS:
        return s->trans_status;
    case REG_FIFO_STATUS:
        return t239_spi_fifo_status(s);
    case REG_DMA_CTL:
        return s->dma_ctl;
    case REG_DMA_BLK:
        return s->dma_blk;
    case REG_INTR_MASK:
        return s->intr_mask;
    case REG_RX_FIFO:
    case REG_RX_DATA:
        if (s->rx_count == 0) {
            s->fifo_errors |= 1u << 4;   /* RX underflow */
            return 0;
        }
        v = s->rx_fifo[s->rx_head];
        s->rx_head = (s->rx_head + 1) % FIFO_DEPTH;
        s->rx_count--;
        return v;
    default:
        if (offset < sizeof(s->misc)) {
            return s->misc[offset / 4];
        }
        return 0;
    }
}

static void t239_spi_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    T239SpiState *s = opaque;
    unsigned cs;

    switch (offset) {
    case REG_COMMAND1:
        s->command1 = value;
        if (value & CMD1_CS_SW_HW) {
            /* Software chip select: CS_SW_VAL low selects. */
            cs = CMD1_CS_SEL(value);
            t239_spi_set_cs(s, cs, !(value & CMD1_CS_SW_VAL));
        }
        if (value & CMD1_PIO) {
            t239_spi_transfer(s);
        }
        break;
    case REG_COMMAND2:
        s->command2 = value;
        break;
    case REG_TIMING1:
        s->timing1 = value;
        break;
    case REG_TIMING2:
        s->timing2 = value;
        break;
    case REG_TRANS_STATUS:
        /* Write 1 to clear RDY. */
        if (value & STATUS_RDY) {
            s->trans_status &= ~STATUS_RDY;
        }
        t239_spi_update_irq(s);
        break;
    case REG_FIFO_STATUS:
        s->fifo_errors &= ~(value & FIFO_ERRORS);
        if (value & FIFO_TX_FLUSH) {
            s->tx_head = s->tx_count = 0;
        }
        if (value & FIFO_RX_FLUSH) {
            s->rx_head = s->rx_count = 0;
        }
        break;
    case REG_DMA_CTL:
        s->dma_ctl = value;
        t239_spi_update_irq(s);
        break;
    case REG_DMA_BLK:
        s->dma_blk = value & 0xffff;
        break;
    case REG_INTR_MASK:
        s->intr_mask = value;
        t239_spi_update_irq(s);
        break;
    case REG_TX_FIFO:
    case REG_TX_DATA:
        if (s->tx_count == FIFO_DEPTH) {
            s->fifo_errors |= 1u << 7;   /* TX overflow */
            break;
        }
        s->tx_fifo[(s->tx_head + s->tx_count) % FIFO_DEPTH] = value;
        s->tx_count++;
        break;
    default:
        if (offset < sizeof(s->misc)) {
            s->misc[offset / 4] = value;
        }
        break;
    }
}

static const MemoryRegionOps t239_spi_ops = {
    .read = t239_spi_read,
    .write = t239_spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void t239_spi_reset(DeviceState *dev)
{
    T239SpiState *s = T239_SPI(dev);
    unsigned i;

    s->command1 = 0x43c01807;   /* Tegra114 reset value: master, 8 bits */
    s->command2 = s->timing1 = s->timing2 = 0;
    s->trans_status = s->fifo_errors = s->dma_ctl = s->dma_blk = 0;
    s->intr_mask = INTR_MASK_ALL;
    memset(s->misc, 0, sizeof(s->misc));
    s->tx_head = s->tx_count = s->rx_head = s->rx_count = 0;
    for (i = 0; i < NUM_CS; i++) {
        s->cs_active[i] = true;
        t239_spi_set_cs(s, i, false);
    }
    t239_spi_update_irq(s);
}

static int t239_spi_post_load(void *opaque, int version_id)
{
    T239SpiState *s = opaque;
    unsigned i;

    if (s->tx_head >= FIFO_DEPTH || s->tx_count > FIFO_DEPTH ||
        s->rx_head >= FIFO_DEPTH || s->rx_count > FIFO_DEPTH) {
        return -EINVAL;
    }
    for (i = 0; i < NUM_CS; i++) {
        qemu_set_irq(s->cs[i], !s->cs_active[i]);
    }
    t239_spi_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_t239_spi = {
    .name = "t239-spi",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = t239_spi_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(command1, T239SpiState),
        VMSTATE_UINT32(command2, T239SpiState),
        VMSTATE_UINT32(timing1, T239SpiState),
        VMSTATE_UINT32(timing2, T239SpiState),
        VMSTATE_UINT32(trans_status, T239SpiState),
        VMSTATE_UINT32(fifo_errors, T239SpiState),
        VMSTATE_UINT32(dma_ctl, T239SpiState),
        VMSTATE_UINT32(dma_blk, T239SpiState),
        VMSTATE_UINT32(intr_mask, T239SpiState),
        VMSTATE_UINT32_ARRAY(misc, T239SpiState, 0x100),
        VMSTATE_UINT32_ARRAY(tx_fifo, T239SpiState, FIFO_DEPTH),
        VMSTATE_UINT32(tx_head, T239SpiState),
        VMSTATE_UINT32(tx_count, T239SpiState),
        VMSTATE_UINT32_ARRAY(rx_fifo, T239SpiState, FIFO_DEPTH),
        VMSTATE_UINT32(rx_head, T239SpiState),
        VMSTATE_UINT32(rx_count, T239SpiState),
        VMSTATE_BOOL_ARRAY(cs_active, T239SpiState, NUM_CS),
        VMSTATE_END_OF_LIST()
    }
};

static void t239_spi_init(Object *obj)
{
    T239SpiState *s = T239_SPI(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &t239_spi_ops, s, "t239-spi", 0x1000);
    sysbus_init_mmio(sbd, &s->mmio);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->cs, "cs", NUM_CS);
    s->bus = ssi_create_bus(DEVICE(obj), "spi");
}

static void t239_spi_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->reset = t239_spi_reset;
    dc->vmsd = &vmstate_t239_spi;
    dc->desc = "NVIDIA T239 SPI controller";
}

static const TypeInfo t239_spi_info = {
    .name = TYPE_T239_SPI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239SpiState),
    .instance_init = t239_spi_init,
    .class_init = t239_spi_class_init,
};

static void t239_spi_register_types(void)
{
    type_register_static(&t239_spi_info);
}

type_init(t239_spi_register_types)
