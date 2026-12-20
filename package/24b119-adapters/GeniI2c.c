// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm GENI serial-engine I2C master, FIFO (PIO) mode, polled. Register layout and bus sequences follow the
// mainline i2c-qcom-geni driver; the platform supplies the register callbacks, clock vote and pin mux.
#include "GeniI2c.h"

static inline uint32_t rd(struct geni_i2c *s, uint32_t reg) { return s->se.rd(s->se.ctx, reg); }
static inline void wr(struct geni_i2c *s, uint32_t reg, uint32_t value) { s->se.wr(s->se.ctx, reg, value); }
static inline void delay_us(struct geni_i2c *s, unsigned us) { if (s->se.delay_us) s->se.delay_us(s->se.ctx, us); }

static int wait_idle(struct geni_i2c *s)
{
    for (unsigned i = 0; i < s->poll_limit; ++i) {
        if (!(rd(s, SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE)) return 0;
        delay_us(s, 10);
    }
    return GENI_ERR_TIMEOUT;
}

static void snapshot(struct geni_i2c *s)
{
    s->snap_status = rd(s, SE_GENI_STATUS);
    s->snap_irq = rd(s, SE_GENI_M_IRQ_STATUS);
    s->snap_ios = rd(s, SE_GENI_IOS);
    s->snap_txfs = rd(s, SE_GENI_TX_FIFO_STATUS);
    s->snap_rxfs = rd(s, SE_GENI_RX_FIFO_STATUS);
    s->snap_valid = 1;
}

static int wait_done(struct geni_i2c *s)
{
    for (unsigned i = 0; i < s->poll_limit; ++i) {
        const uint32_t irq = rd(s, SE_GENI_M_IRQ_STATUS);
        if (irq & (GENI_M_GP_IRQ1 | GENI_M_GP_IRQ3 | GENI_M_GP_IRQ4 | GENI_M_CMD_FAILURE | GENI_M_ILLEGAL_CMD |
                   GENI_M_CMD_OVERRUN | GENI_M_TX_FIFO_RD_ERR | GENI_M_TX_FIFO_WR_ERR | GENI_M_RX_FIFO_RD_ERR |
                   GENI_M_RX_FIFO_WR_ERR)) {
            wr(s, SE_GENI_M_IRQ_CLEAR, irq);
            snapshot(s);
            return (irq & GENI_M_GP_IRQ1) ? GENI_ERR_NACK : GENI_ERR_IO;
        }
        if (irq & GENI_M_CMD_DONE) {
            wr(s, SE_GENI_M_IRQ_CLEAR, irq);
            return 0;
        }
        delay_us(s, 10);
    }
    snapshot(s);
    /* Give the bus back: cancel the command so the next transfer starts from an idle engine. */
    wr(s, SE_GENI_M_CMD_CTRL_REG, GENI_M_CMD_CANCEL);
    for (unsigned i = 0; i < 100; ++i) {
        if (rd(s, SE_GENI_M_IRQ_STATUS) & GENI_M_CMD_CANCEL_DONE) break;
        delay_us(s, 10);
    }
    wr(s, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    return GENI_ERR_TIMEOUT;
}

/* Issue one M_CMD: opcode, slave address, transfer length, and whether the bus is released at the end. */
static int start_cmd(struct geni_i2c *s, uint32_t op, uint8_t address, size_t len, int stop, int write)
{
    int status = wait_idle(s);
    if (status) return status;
    wr(s, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(s, write ? SE_I2C_TX_TRANS_LEN : SE_I2C_RX_TRANS_LEN, (uint32_t)len);
    uint32_t param = ((uint32_t)address << GENI_I2C_SLV_ADDR_SHIFT) & GENI_I2C_SLV_ADDR_MASK;
    if (!stop) param |= GENI_I2C_STOP_STRETCH;
    wr(s, SE_GENI_M_CMD0, (op << GENI_M_OPCODE_SHIFT) | (param & GENI_M_PARAMS_MASK));
    return 0;
}

int geni_i2c_read_info(struct geni_i2c *s)
{
    if (!s || !s->se.rd || !s->se.wr || !s->wrapper.rd) return GENI_ERR_PARAM;
    const uint32_t fw = rd(s, GENI_FW_REVISION_RO);
    s->info.fw_revision = fw;
    s->info.protocol = (fw >> GENI_FW_PROTO_SHIFT) & 0xffu;
    s->info.if_disable = rd(s, GENI_IF_DISABLE_RO);
    s->info.fifo_disabled = (s->info.if_disable & GENI_FIFO_IF_DISABLE) != 0;
    s->info.geni_status = rd(s, SE_GENI_STATUS);
    s->info.hw_param0 = rd(s, SE_HW_PARAM_0);
    s->info.qup_hw_version = s->wrapper.rd(s->wrapper.ctx, QUPV3_HW_VER_REG);
    const uint32_t major = s->info.qup_hw_version >> 28, minor = (s->info.qup_hw_version >> 16) & 0xfff;
    const uint32_t mask = ((major == 3 && minor >= 10) || major > 3) ? 0xff0000u : 0x3f0000u;
    s->info.tx_fifo_depth = (s->info.hw_param0 & mask) >> 16;
    s->info.fifo_width_bits = (s->info.hw_param0 >> 24) & 0x3f;
    return 0;
}

int geni_i2c_init(struct geni_i2c *s)
{
    if (!s || !s->se.rd || !s->se.wr) return GENI_ERR_PARAM;
    if (!s->poll_limit) s->poll_limit = 20000;
    if (s->info.protocol == 0) {
        int status = geni_i2c_read_info(s);
        if (status) return status;
    }
    if (s->info.protocol != GENI_PROTO_I2C) return GENI_ERR_PROTO;
    if (s->info.fifo_disabled) return GENI_ERR_NOTSUP;
    if (s->info.tx_fifo_depth < 4) return GENI_ERR_NODEV;
    wr(s, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(s, SE_GENI_S_IRQ_CLEAR, 0xffffffffu);
    wr(s, SE_DMA_TX_IRQ_CLR, 0xffffffffu);
    wr(s, SE_DMA_RX_IRQ_CLR, 0xffffffffu);
    wr(s, SE_IRQ_EN, 0xffffffffu);
    wr(s, SE_GENI_CGC_CTRL, rd(s, SE_GENI_CGC_CTRL) | GENI_DEFAULT_CGC_EN);
    wr(s, SE_DMA_GENERAL_CFG, rd(s, SE_DMA_GENERAL_CFG) | GENI_AHB_SEC_SLV_CGC_ON | GENI_DMA_AHB_SLV_CGC_ON |
        GENI_DMA_TX_CGC_ON | GENI_DMA_RX_CGC_ON);
    wr(s, GENI_OUTPUT_CTRL, GENI_DEFAULT_IO_OUTPUT_CTRL);
    wr(s, GENI_FORCE_DEFAULT_REG, GENI_FORCE_DEFAULT);
    wr(s, SE_GENI_M_IRQ_EN, GENI_M_COMMON_IRQ_EN);
    wr(s, SE_GENI_S_IRQ_EN, GENI_S_COMMON_IRQ_EN);
    wr(s, SE_IRQ_EN, GENI_IRQ_M | GENI_IRQ_S | GENI_IRQ_DMA_TX | GENI_IRQ_DMA_RX);
    wr(s, SE_GENI_DMA_MODE_EN, rd(s, SE_GENI_DMA_MODE_EN) & ~GENI_DMA_MODE_EN);
    wr(s, SE_GENI_TX_WATERMARK_REG, 1);
    wr(s, SE_GENI_RX_WATERMARK_REG, s->info.tx_fifo_depth - 3);
    wr(s, SE_GENI_RX_RFR_WATERMARK_REG, s->info.tx_fifo_depth - 2);
    s->snap_valid = 0;
    return 0;
}

int geni_i2c_set_clock(struct geni_i2c *s, unsigned rate_hz, unsigned src_hz, unsigned clk_sel)
{
    if (!s || !s->se.wr) return GENI_ERR_PARAM;
    struct { unsigned freq, div, high, low, cycle; } table19[] = {
        {100000, 7, 10, 12, 26}, {400000, 2, 5, 11, 22}, {1000000, 1, 2, 8, 18}, {0, 0, 0, 0, 0}};
    struct { unsigned freq, div, high, low, cycle; } table32[] = {
        {100000, 12, 9, 10, 26}, {400000, 4, 3, 9, 19}, {1000000, 2, 3, 5, 15}, {0, 0, 0, 0, 0}};
    const int use32 = src_hz == 32000000u;
    unsigned div_sel, high, low, cycle;
    int found = 0;
    if (use32) {
        for (unsigned i = 0; table32[i].freq; ++i)
            if (table32[i].freq >= rate_hz) { div_sel = table32[i].div; high = table32[i].high; low = table32[i].low; cycle = table32[i].cycle; found = 1; break; }
    } else {
        for (unsigned i = 0; table19[i].freq; ++i)
            if (table19[i].freq >= rate_hz) { div_sel = table19[i].div; high = table19[i].high; low = table19[i].low; cycle = table19[i].cycle; found = 1; break; }
    }
    if (!found) return GENI_ERR_PARAM;
    wr(s, SE_GENI_CLK_SEL, clk_sel);
    wr(s, GENI_SER_M_CLK_CFG, ((div_sel & GENI_CLK_DIV_MAX) << GENI_CLK_DIV_SHIFT) | GENI_SER_CLK_EN);
    wr(s, SE_I2C_SCL_COUNTERS, ((high & 0x3ffu) << GENI_I2C_HIGH_COUNTER_SHIFT) |
        ((low & 0x3ffu) << GENI_I2C_LOW_COUNTER_SHIFT) | (cycle & GENI_I2C_CYCLE_COUNTER_MASK));
    s->cur_hz = rate_hz;
    return 0;
}

int geni_i2c_write(struct geni_i2c *s, uint8_t address, const uint8_t *data, size_t len, int stop)
{
    if (!s || !s->se.wr || (!data && len)) return GENI_ERR_PARAM;
    if (len > 0xffffffu) return GENI_ERR_PARAM;
    int status = start_cmd(s, GENI_I2C_WRITE, address, len, stop, 1);
    if (status) return status;
    size_t written = 0;
    while (written < len) {
        const uint32_t used = rd(s, SE_GENI_TX_FIFO_STATUS) & GENI_TX_WC_MASK;
        unsigned slot = s->info.tx_fifo_depth > used ? s->info.tx_fifo_depth - used : 0;
        if (!slot) { delay_us(s, 10); continue; }
        while (slot-- && written < len) {
            uint32_t word = 0;
            unsigned bytes = 0;
            while (bytes < 4 && written < len) word |= (uint32_t)data[written++] << (8 * bytes++);
            wr(s, SE_GENI_TX_FIFOn, word);
        }
    }
    return wait_done(s);
}

int geni_i2c_read(struct geni_i2c *s, uint8_t address, uint8_t *data, size_t len, int stop)
{
    if (!s || !s->se.wr || (!data && len)) return GENI_ERR_PARAM;
    if (len > 0xffffffu) return GENI_ERR_PARAM;
    int status = start_cmd(s, GENI_I2C_READ, address, len, stop, 0);
    if (status) return status;
    size_t got = 0;
    for (unsigned i = 0; i < s->poll_limit && got < len; ++i) {
        const uint32_t rxfs = rd(s, SE_GENI_RX_FIFO_STATUS);
        uint32_t words_needed = (uint32_t)((len - got + 3) / 4);
        const uint32_t words = rxfs & GENI_RX_WC_MASK;
        if (!words) { delay_us(s, 10); continue; }
        uint32_t take = words < words_needed ? words : words_needed;
        for (uint32_t w = 0; w < take; ++w) {
            const uint32_t word = rd(s, SE_GENI_RX_FIFOn);
            for (unsigned b = 0; b < 4 && got < len; ++b) data[got++] = (uint8_t)(word >> (8 * b));
        }
    }
    const int done = wait_done(s);
    if (done) return done;
    return got == len ? 0 : GENI_ERR_IO;
}

int geni_i2c_read_regs(struct geni_i2c *s, uint8_t address, uint8_t reg, uint8_t *data, size_t len)
{
    int status = geni_i2c_write(s, address, &reg, 1, 0);
    if (status) return status;
    return geni_i2c_read(s, address, data, len, 1);
}
