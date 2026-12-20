// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm GENI serial-engine I2C master, FIFO (PIO) mode. Register layout and sequences follow the study of the
// mainline i2c-qcom-geni driver and the SPI sibling in this tree (no code copied). No board addresses, clocks or
// pins here: the caller maps the SE and wrapper and votes the clocks.
#ifndef GENI_I2C_H
#define GENI_I2C_H
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Serial-engine registers (offsets from the SE base). The shared ones match GeniSpi.h.
#define GENI_FORCE_DEFAULT_REG 0x20
#define GENI_OUTPUT_CTRL 0x24
#define SE_GENI_CGC_CTRL 0x28
#define SE_GENI_STATUS 0x40
#define GENI_SER_M_CLK_CFG 0x48
#define GENI_IF_DISABLE_RO 0x64
#define GENI_FW_REVISION_RO 0x68
#define SE_GENI_CLK_SEL 0x7c
#define SE_GENI_GP_LENGTH 0x5c
#define SE_GENI_DMA_MODE_EN 0x258
#define SE_I2C_TX_TRANS_LEN 0x26c
#define SE_I2C_RX_TRANS_LEN 0x270
#define SE_I2C_SCL_COUNTERS 0x278
#define SE_GENI_M_CMD0 0x600
#define SE_GENI_M_CMD_CTRL_REG 0x604
#define SE_GENI_M_IRQ_STATUS 0x610
#define SE_GENI_M_IRQ_EN 0x614
#define SE_GENI_M_IRQ_CLEAR 0x618
#define SE_GENI_S_IRQ_EN 0x644
#define SE_GENI_S_IRQ_CLEAR 0x648
#define SE_GENI_TX_FIFOn 0x700
#define SE_GENI_RX_FIFOn 0x780
#define SE_GENI_TX_FIFO_STATUS 0x800
#define SE_GENI_RX_FIFO_STATUS 0x804
#define SE_GENI_TX_WATERMARK_REG 0x80c
#define SE_GENI_RX_WATERMARK_REG 0x810
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814
#define SE_GENI_IOS 0x908
#define SE_IRQ_EN 0xe1c
#define SE_HW_PARAM_0 0xe24
#define SE_DMA_GENERAL_CFG 0xe30
#define SE_DMA_TX_IRQ_CLR 0xc44
#define SE_DMA_RX_IRQ_CLR 0xd44
#define SE_DMA_TX_IRQ_STAT 0xc40
#define SE_DMA_RX_IRQ_STAT 0xd40
#define SE_DMA_TX_FSM_RST 0xc58
#define SE_DMA_RX_FSM_RST 0xd58
// Wrapper register (offset from the QUP wrapper base).
#define QUPV3_HW_VER_REG 0x4

// Protocol reported in GENI_FW_REVISION_RO. The SPI sibling reads the same field as 1 for its engine; I2C is 3 in the
// geni-se firmware protocol enumeration (none 0, spi 1, uart 2, i2c 3). The probe logs what it actually reads.
#define GENI_PROTO_I2C 3

// M_CMD opcodes for I2C (mainline I2C_WRITE / I2C_READ).
#define GENI_I2C_WRITE 0x1
#define GENI_I2C_READ 0x2
#define GENI_I2C_WRITE_READ 0x3
// M_CMD params
#define GENI_I2C_STOP_STRETCH (1u << 2)   // keep the bus for the next message instead of issuing STOP
#define GENI_I2C_IGNORE_ADD_NACK (1u << 6)
#define GENI_I2C_SLV_ADDR_SHIFT 9
#define GENI_I2C_SLV_ADDR_MASK (0x7fu << GENI_I2C_SLV_ADDR_SHIFT)

// SCL counter fields
#define GENI_I2C_HIGH_COUNTER_SHIFT 20
#define GENI_I2C_LOW_COUNTER_SHIFT 10
#define GENI_I2C_CYCLE_COUNTER_MASK 0x3ffu

// Register field values shared with the SPI driver.
#define GENI_FORCE_DEFAULT (1u << 0)
#define GENI_SER_CLK_EN (1u << 0)
#define GENI_CLK_DIV_SHIFT 4
#define GENI_CLK_DIV_MAX 0xfffu
#define GENI_FIFO_IF_DISABLE (1u << 0)
#define GENI_FW_PROTO_SHIFT 8
#define GENI_DMA_MODE_EN (1u << 0)
#define GENI_DEFAULT_CGC_EN 0x7fu
#define GENI_DEFAULT_IO_OUTPUT_CTRL 0x7fu
#define GENI_M_OPCODE_SHIFT 27
#define GENI_M_PARAMS_MASK 0x7ffffffu
#define GENI_M_CMD_CANCEL (1u << 2)
#define GENI_M_CMD_ABORT (1u << 1)
#define GENI_STATUS_M_ACTIVE (1u << 0)
#define GENI_STATUS_M_HALTED (1u << 1)
// SE_IRQ_EN
#define GENI_IRQ_DMA_RX (1u << 0)
#define GENI_IRQ_DMA_TX (1u << 1)
#define GENI_IRQ_M (1u << 2)
#define GENI_IRQ_S (1u << 3)
// SE_DMA_GENERAL_CFG
#define GENI_DMA_RX_CGC_ON (1u << 0)
#define GENI_DMA_TX_CGC_ON (1u << 1)
#define GENI_DMA_AHB_SLV_CGC_ON (1u << 2)
#define GENI_AHB_SEC_SLV_CGC_ON (1u << 3)
// M_IRQ bits
#define GENI_M_CMD_DONE (1u << 0)
#define GENI_M_CMD_OVERRUN (1u << 1)
#define GENI_M_ILLEGAL_CMD (1u << 2)
#define GENI_M_CMD_FAILURE (1u << 3)
#define GENI_M_CMD_CANCEL_DONE (1u << 4)
#define GENI_M_CMD_ABORT_DONE (1u << 5)
#define GENI_M_GP_IRQ0 (1u << 8)
#define GENI_M_GP_IRQ1 (1u << 9)   // addr/data NACK
#define GENI_M_GP_IRQ2 (1u << 10)
#define GENI_M_GP_IRQ3 (1u << 11)  // bus protocol error
#define GENI_M_GP_IRQ4 (1u << 12)  // arbitration lost
#define GENI_M_GP_IRQ5 (1u << 13)
#define GENI_M_IO_DATA_DEASSERT (1u << 22)
#define GENI_M_IO_DATA_ASSERT (1u << 23)
#define GENI_M_RX_FIFO_RD_ERR (1u << 24)
#define GENI_M_RX_FIFO_WR_ERR (1u << 25)
#define GENI_M_RX_FIFO_WATERMARK (1u << 26)
#define GENI_M_RX_FIFO_LAST (1u << 27)
#define GENI_M_TX_FIFO_RD_ERR (1u << 28)
#define GENI_M_TX_FIFO_WR_ERR (1u << 29)
#define GENI_M_TX_FIFO_WATERMARK (1u << 30)
#define GENI_M_COMMON_IRQ_EN (0x7eu | GENI_M_IO_DATA_DEASSERT | GENI_M_IO_DATA_ASSERT | GENI_M_RX_FIFO_RD_ERR | \
                              GENI_M_RX_FIFO_WR_ERR | GENI_M_TX_FIFO_RD_ERR | GENI_M_TX_FIFO_WR_ERR)
#define GENI_S_COMMON_IRQ_EN (0x3eu | 0x3e00u | (1u << 24) | (1u << 25))
#define GENI_M_ERRORS (GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_CMD_FAILURE | GENI_M_RX_FIFO_RD_ERR | \
                       GENI_M_RX_FIFO_WR_ERR | GENI_M_TX_FIFO_RD_ERR | GENI_M_TX_FIFO_WR_ERR | \
                       GENI_M_GP_IRQ1 | GENI_M_GP_IRQ3 | GENI_M_GP_IRQ4)
// RX_FIFO_STATUS / TX_FIFO_STATUS
#define GENI_RX_LAST (1u << 31)
#define GENI_RX_LAST_VALID_SHIFT 28
#define GENI_RX_LAST_VALID_MASK 7u
#define GENI_RX_WC_MASK 0x1ffffffu
#define GENI_TX_WC_MASK 0x1ffffffu

#define GENI_ERR_PARAM (-22)
#define GENI_ERR_PROTO (-71)
#define GENI_ERR_NODEV (-19)
#define GENI_ERR_TIMEOUT (-110)
#define GENI_ERR_IO (-5)
#define GENI_ERR_NACK (-6)
#define GENI_ERR_NOTSUP (-95)

struct geni_io {
    void *ctx;
    uint32_t (*rd)(void *ctx, uint32_t reg);
    void (*wr)(void *ctx, uint32_t reg, uint32_t value);
    void (*delay_us)(void *ctx, unsigned us);
};

struct geni_i2c_info {
    uint32_t fw_revision, protocol, if_disable, hw_param0, geni_status;
    uint32_t qup_hw_version;
    unsigned tx_fifo_depth, fifo_width_bits;
    int fifo_disabled;
};

struct geni_i2c {
    struct geni_io se;
    struct geni_io wrapper;
    struct geni_i2c_info info;
    unsigned poll_limit;          // iterations of a completion wait before giving up
    unsigned cur_hz;
    uint32_t snap_irq, snap_status, snap_ios, snap_txfs, snap_rxfs;
    int snap_valid;
};

// Read-only: protocol, FIFO geometry, FIFO-disable flag, version. Only valid once the SE clocks run.
int geni_i2c_read_info(struct geni_i2c *s);
// Validate the engine is an I2C SE with a usable FIFO and program controller defaults (no clock programming).
int geni_i2c_init(struct geni_i2c *s);
// Program the SE source clock index and the SCL counters for `rate_hz` from a `src_hz` source (19200000 or 32000000).
int geni_i2c_set_clock(struct geni_i2c *s, unsigned rate_hz, unsigned src_hz, unsigned clk_sel);
// One write, one read, or a register read (write of `reg` followed by a STOP_STRETCH read of `len` bytes).
int geni_i2c_write(struct geni_i2c *s, uint8_t address, const uint8_t *data, size_t len, int stop);
int geni_i2c_read(struct geni_i2c *s, uint8_t address, uint8_t *data, size_t len, int stop);
int geni_i2c_read_regs(struct geni_i2c *s, uint8_t address, uint8_t reg, uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif
