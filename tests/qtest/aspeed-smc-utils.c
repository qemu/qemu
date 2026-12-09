/*
 * QTest testcase for the M25P80 Flash (Using the Aspeed SPI
 * Controller)
 *
 * Copyright (C) 2016 IBM Corp.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest-single.h"
#include "qemu/bitops.h"
#include "aspeed-smc-utils.h"

/*
 * Use an explicit bswap for the values read/wrote to the flash region
 * as they are BE and the Aspeed CPU is LE.
 */
static inline uint32_t make_be32(uint32_t data)
{
    return bswap32(data);
}

static inline void spi_writel(const AspeedSMCTestData *data, uint64_t offset,
                              uint32_t value)
{
    qtest_writel(data->s, data->spi_base + offset, value);
}

static inline uint32_t spi_readl(const AspeedSMCTestData *data, uint64_t offset)
{
    return qtest_readl(data->s, data->spi_base + offset);
}

static inline void flash_writeb(const AspeedSMCTestData *data, uint64_t offset,
                                uint8_t value)
{
    qtest_writeb(data->s, data->flash_base + offset, value);
}

static inline void flash_writel(const AspeedSMCTestData *data, uint64_t offset,
                                uint32_t value)
{
    qtest_writel(data->s, data->flash_base + offset, value);
}

static inline uint8_t flash_readb(const AspeedSMCTestData *data,
                                  uint64_t offset)
{
    return qtest_readb(data->s, data->flash_base + offset);
}

static inline uint32_t flash_readl(const AspeedSMCTestData *data,
                                   uint64_t offset)
{
    return qtest_readl(data->s, data->flash_base + offset);
}

/*
 * Data FIFO port, in spi_base's register bank (not flash_base). Accesses
 * through the FIFO require the complete user-mode transaction (opcode,
 * address, and data). Assumes CS0, whose FIFO slot is at R_DATA_FIFO.
 */
static inline void datafifo_writeb(const AspeedSMCTestData *data,
                                   uint8_t value)
{
    qtest_writeb(data->s, data->spi_base + R_DATA_FIFO, value);
}

static inline void datafifo_writel(const AspeedSMCTestData *data,
                                   uint32_t value)
{
    spi_writel(data, R_DATA_FIFO, value);
}

static inline uint32_t datafifo_readl(const AspeedSMCTestData *data)
{
    return spi_readl(data, R_DATA_FIFO);
}

static void spi_conf(const AspeedSMCTestData *data, uint32_t value)
{
    uint32_t conf = spi_readl(data, R_CONF);

    conf |= value;
    spi_writel(data, R_CONF, conf);
}

static void spi_conf_remove(const AspeedSMCTestData *data, uint32_t value)
{
    uint32_t conf = spi_readl(data, R_CONF);

    conf &= ~value;
    spi_writel(data, R_CONF, conf);
}

static void spi_ce_ctrl(const AspeedSMCTestData *data, uint32_t value)
{
    uint32_t conf = spi_readl(data, R_CE_CTRL);

    conf |= value;
    spi_writel(data, R_CE_CTRL, conf);
}

static void spi_ctrl_setmode(const AspeedSMCTestData *data, uint8_t mode,
                             uint8_t cmd)
{
    uint32_t ctrl_reg = R_CTRL0 + data->cs * 4;
    uint32_t ctrl = spi_readl(data, ctrl_reg);
    ctrl &= ~(CTRL_USERMODE | 0xff << 16);
    ctrl |= mode | (cmd << 16);
    spi_writel(data, ctrl_reg, ctrl);
}

/* Set FREADMODE with a fast read command and 1 dummy byte */
static void spi_ctrl_set_fast_read(const AspeedSMCTestData *data, uint8_t cmd)
{
    uint32_t ctrl_reg = R_CTRL0 + data->cs * 4;
    uint32_t ctrl = spi_readl(data, ctrl_reg);
    uint32_t iomode = 0;

    if (cmd == DOR) {
        iomode = CTRL_IO_DUAL_DATA;
    } else if (cmd == QOR) {
        iomode = CTRL_IO_QUAD_DATA;
    }

    ctrl &= ~(CTRL_USERMODE | (0xff << 16) |
              (0x3 << CTRL_DUMMY_LOW_SHIFT) |
              (0x1 << CTRL_DUMMY_HIGH_SHIFT) |
              CTRL_IO_MODE_MASK);
    ctrl |= CTRL_FREADMODE | (cmd << 16) |
            (1 << CTRL_DUMMY_LOW_SHIFT) |
            iomode;
    spi_writel(data, ctrl_reg, ctrl);
}

static void spi_ctrl_start_user(const AspeedSMCTestData *data)
{
    uint32_t ctrl_reg = R_CTRL0 + data->cs * 4;
    uint32_t ctrl = spi_readl(data, ctrl_reg);

    ctrl |= CTRL_USERMODE | CTRL_CE_STOP_ACTIVE;
    spi_writel(data, ctrl_reg, ctrl);

    ctrl &= ~CTRL_CE_STOP_ACTIVE;
    spi_writel(data, ctrl_reg, ctrl);
}

static void spi_ctrl_stop_user(const AspeedSMCTestData *data)
{
    uint32_t ctrl_reg = R_CTRL0 + data->cs * 4;
    uint32_t ctrl = spi_readl(data, ctrl_reg);

    ctrl |= CTRL_USERMODE | CTRL_CE_STOP_ACTIVE;
    spi_writel(data, ctrl_reg, ctrl);
}

static void spi_ctrl_set_io_mode(const AspeedSMCTestData *data, uint32_t value)
{
    uint32_t ctrl_reg = R_CTRL0 + data->cs * 4;
    uint32_t ctrl = spi_readl(data, ctrl_reg);
    uint32_t mode;

    mode = value & CTRL_IO_MODE_MASK;
    ctrl &= ~CTRL_IO_MODE_MASK;
    ctrl |= mode;
    spi_writel(data, ctrl_reg, ctrl);
}

static void flash_reset(const AspeedSMCTestData *data)
{
    spi_conf(data, 1 << (CONF_ENABLE_W0 + data->cs));

    spi_ctrl_start_user(data);
    flash_writeb(data, 0, RESET_ENABLE);
    flash_writeb(data, 0, RESET_MEMORY);
    flash_writeb(data, 0, WREN);
    flash_writeb(data, 0, BULK_ERASE);
    flash_writeb(data, 0, WRDI);
    spi_ctrl_stop_user(data);

    spi_conf_remove(data, 1 << (CONF_ENABLE_W0 + data->cs));
}

static void read_page(const AspeedSMCTestData *data, uint32_t addr,
                      uint32_t *page)
{
    int i;

    spi_ctrl_start_user(data);

    flash_writeb(data, 0, EN_4BYTE_ADDR);
    flash_writeb(data, 0, READ);
    flash_writel(data, 0, make_be32(addr));

    /* Continuous read are supported */
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(flash_readl(data, 0));
    }
    spi_ctrl_stop_user(data);
}

static void read_page_mem(const AspeedSMCTestData *data, uint32_t addr,
                          uint32_t *page)
{
    int i;

    /* move out USER mode to use direct reads from the AHB bus */
    spi_ctrl_setmode(data, CTRL_READMODE, READ);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(flash_readl(data, addr + i * 4));
    }
}

typedef void (*read_page_mem_fn)(const AspeedSMCTestData *data,
                                 uint32_t addr, uint32_t *page);

static void write_page_mem(const AspeedSMCTestData *data, uint32_t addr,
                           uint32_t write_value)
{
    /*
     * Direct mode (AHB) writes deassert CS after each PP,
     * which clears WEL. Re-send WREN before each PP
     */
    for (int i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        spi_ctrl_start_user(data);
        flash_writeb(data, 0, WREN);
        spi_ctrl_stop_user(data);

        spi_ctrl_setmode(data, CTRL_WRITEMODE, PP);

        flash_writel(data, addr + i * 4, write_value);
    }
}

static void assert_page_mem(const AspeedSMCTestData *data, uint32_t addr,
                            uint32_t expected_value)
{
    uint32_t page[FLASH_PAGE_SIZE / 4];
    read_page_mem(data, addr, page);
    for (int i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, expected_value);
    }
}

void aspeed_smc_test_read_jedec(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t jedec = 0x0;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, JEDEC_READ);
    jedec |= flash_readb(test_data, 0) << 16;
    jedec |= flash_readb(test_data, 0) << 8;
    jedec |= flash_readb(test_data, 0);
    spi_ctrl_stop_user(test_data);

    flash_reset(test_data);

    g_assert_cmphex(jedec, ==, test_data->jedec_id);
}

void aspeed_smc_test_erase_sector(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t some_page_addr = test_data->page_addr;
    uint32_t next_sector_addr = some_page_addr + 65536;
    uint32_t page[FLASH_PAGE_SIZE / 4];
    int i;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    /*
     * Previous page should be full of 0xffs after backend is
     * initialized
     */
    read_page(test_data, some_page_addr - FLASH_PAGE_SIZE, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, 0xffffffff);
    }

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, EN_4BYTE_ADDR);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, PP);
    flash_writel(test_data, 0, make_be32(some_page_addr));

    /* Fill the page with its own addresses */
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        flash_writel(test_data, 0, make_be32(some_page_addr + i * 4));
    }
    spi_ctrl_stop_user(test_data);

    /* Check the page is correctly written */
    read_page(test_data, some_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, some_page_addr + i * 4);
    }

    /* Mark the first byte outside the sector to check that it is preserved */
    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, PP);
    flash_writel(test_data, 0, make_be32(next_sector_addr));
    flash_writeb(test_data, 0, 0);
    spi_ctrl_stop_user(test_data);

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, EN_4BYTE_ADDR);
    flash_writeb(test_data, 0, ERASE_SECTOR);
    flash_writel(test_data, 0, make_be32(some_page_addr + 1));
    spi_ctrl_stop_user(test_data);

    /* Check the page is erased */
    read_page(test_data, some_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, 0xffffffff);
    }

    read_page(test_data, next_sector_addr, page);
    g_assert_cmphex(page[0], ==, 0x00ffffff);

    flash_reset(test_data);
}

void aspeed_smc_test_erase_all(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t some_page_addr = test_data->page_addr;
    uint32_t page[FLASH_PAGE_SIZE / 4];
    int i;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    /*
     * Previous page should be full of 0xffs after backend is
     * initialized
     */
    read_page(test_data, some_page_addr - FLASH_PAGE_SIZE, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, 0xffffffff);
    }

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, EN_4BYTE_ADDR);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, PP);
    flash_writel(test_data, 0, make_be32(some_page_addr));

    /* Fill the page with its own addresses */
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        flash_writel(test_data, 0, make_be32(some_page_addr + i * 4));
    }
    spi_ctrl_stop_user(test_data);

    /* Check the page is correctly written */
    read_page(test_data, some_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, some_page_addr + i * 4);
    }

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, BULK_ERASE);
    spi_ctrl_stop_user(test_data);

    /* Check the page is erased */
    read_page(test_data, some_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, 0xffffffff);
    }

    flash_reset(test_data);
}

static void test_write_page(const AspeedSMCTestData *test_data,
                            read_page_mem_fn reader)
{
    uint32_t my_page_addr = test_data->page_addr;
    uint32_t some_page_addr = my_page_addr + FLASH_PAGE_SIZE;
    uint32_t start_addr = my_page_addr + FLASH_PAGE_SIZE - 4;
    uint32_t page[FLASH_PAGE_SIZE / 4];
    int i;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, EN_4BYTE_ADDR);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, PP);
    flash_writel(test_data, 0, make_be32(start_addr));

    /* Fill the page with its own addresses, wrapping at the page boundary */
    flash_writel(test_data, 0, make_be32(start_addr));
    for (i = 0; i < FLASH_PAGE_SIZE / 4 - 1; i++) {
        flash_writel(test_data, 0, make_be32(my_page_addr + i * 4));
    }
    spi_ctrl_stop_user(test_data);

    /* Check what was written */
    reader(test_data, my_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, my_page_addr + i * 4);
    }

    /* Check some other page. It should be full of 0xff */
    reader(test_data, some_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, 0xffffffff);
    }

    flash_reset(test_data);
}

void aspeed_smc_test_write_page(const void *data)
{
    test_write_page(data, read_page);
}

static void flash_write_addr(const AspeedSMCTestData *data, uint32_t addr,
                             unsigned int addr_len)
{
    for (int i = addr_len - 1; i >= 0; i--) {
        flash_writeb(data, 0, addr >> (i * 8));
    }
}

void aspeed_smc_test_page_program(const AspeedSMCTestData *data,
                                 uint32_t page_size, unsigned int addr_len)
{
    uint32_t offsets[] = { 0, page_size - 1 };

    spi_conf(data, 1 << (CONF_ENABLE_W0 + data->cs));
    if (addr_len == 4) {
        spi_ctrl_start_user(data);
        flash_writeb(data, 0, EN_4BYTE_ADDR);
        spi_ctrl_stop_user(data);
    }

    for (int test = 0; test < ARRAY_SIZE(offsets); test++) {
        uint32_t addr = data->page_addr + test * page_size * 3;

        spi_ctrl_start_user(data);
        flash_writeb(data, 0, WREN);
        spi_ctrl_stop_user(data);

        spi_ctrl_start_user(data);
        flash_writeb(data, 0, PP);
        flash_write_addr(data, addr + offsets[test], addr_len);
        for (uint32_t i = 0; i < page_size; i++) {
            uint32_t offset = (offsets[test] + i) % page_size;

            flash_writeb(data, 0, 0xa5 ^ offset);
        }
        if (page_size == 1) {
            /* Extra bytes must not modify the byte or its neighbours */
            flash_writeb(data, 0, 0);
            flash_writeb(data, 0, 0);
        }
        spi_ctrl_stop_user(data);

        spi_ctrl_start_user(data);
        flash_writeb(data, 0, READ);
        flash_write_addr(data, addr, addr_len);
        for (uint32_t i = 0; i < page_size; i++) {
            g_assert_cmphex(flash_readb(data, 0), ==, (uint8_t)(0xa5 ^ i));
        }
        for (uint32_t i = 0; i < page_size; i++) {
            g_assert_cmphex(flash_readb(data, 0), ==, 0xff);
        }
        spi_ctrl_stop_user(data);

        if (addr_len == 4 && addr >= 0x1000000) {
            /* Catch truncation to a 24-bit address */
            spi_ctrl_start_user(data);
            flash_writeb(data, 0, READ);
            flash_write_addr(data, addr & 0xffffff, addr_len);
            for (uint32_t i = 0; i < page_size; i++) {
                g_assert_cmphex(flash_readb(data, 0), ==, 0xff);
            }
            spi_ctrl_stop_user(data);
        }
    }
}

void aspeed_smc_test_aai_program(const AspeedSMCTestData *data)
{
    const uint8_t expected[] = { 0xff, 0x12, 0x34, 0x56, 0x78, 0xff };
    uint32_t addr = data->page_addr + 0xfe;

    spi_conf(data, 1 << (CONF_ENABLE_W0 + data->cs));

    spi_ctrl_start_user(data);
    flash_writeb(data, 0, WREN);
    spi_ctrl_stop_user(data);

    for (int word = 0; word < 2; word++) {
        spi_ctrl_start_user(data);
        flash_writeb(data, 0, AAI_WP);
        if (word == 0) {
            flash_write_addr(data, addr, 3);
        }
        flash_writeb(data, 0, expected[1 + word * 2]);
        flash_writeb(data, 0, expected[2 + word * 2]);
        spi_ctrl_stop_user(data);
    }

    spi_ctrl_start_user(data);
    flash_writeb(data, 0, WRDI);
    spi_ctrl_stop_user(data);

    spi_ctrl_start_user(data);
    flash_writeb(data, 0, READ);
    flash_write_addr(data, addr - 1, 3);
    for (int i = 0; i < ARRAY_SIZE(expected); i++) {
        g_assert_cmphex(flash_readb(data, 0), ==, expected[i]);
    }
    spi_ctrl_stop_user(data);
}

static void test_read_page_mem(const AspeedSMCTestData *test_data,
                               read_page_mem_fn reader)
{
    uint32_t my_page_addr = test_data->page_addr;
    uint32_t some_page_addr = my_page_addr + FLASH_PAGE_SIZE;
    uint32_t page[FLASH_PAGE_SIZE / 4];
    int i;

    /*
     * Enable 4BYTE mode for controller.
     */
    spi_ce_ctrl(test_data, 1 << (CRTL_EXTENDED0 + test_data->cs));

    /* Enable 4BYTE mode for flash. */
    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));
    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, EN_4BYTE_ADDR);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, PP);
    flash_writel(test_data, 0, make_be32(my_page_addr));

    /* Fill the page with its own addresses */
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        flash_writel(test_data, 0, make_be32(my_page_addr + i * 4));
    }
    spi_ctrl_stop_user(test_data);
    spi_conf_remove(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    /* Check what was written */
    reader(test_data, my_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, my_page_addr + i * 4);
    }

    /* Check some other page. It should be full of 0xff */
    reader(test_data, some_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, 0xffffffff);
    }

    flash_reset(test_data);
}

void aspeed_smc_test_read_page_mem(const void *data)
{
    test_read_page_mem(data, read_page_mem);
}

void aspeed_smc_test_write_page_mem(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t my_page_addr = test_data->page_addr;
    uint32_t page[FLASH_PAGE_SIZE / 4];
    int i;

    /*
     * Enable 4BYTE mode for controller.
     */
    spi_ce_ctrl(test_data, 1 << (CRTL_EXTENDED0 + test_data->cs));

    /* Enable 4BYTE mode for flash. */
    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));
    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, EN_4BYTE_ADDR);
    spi_ctrl_stop_user(test_data);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        /* Send WREN before each PP as WEL is cleared */
        spi_ctrl_start_user(test_data);
        flash_writeb(test_data, 0, WREN);
        spi_ctrl_stop_user(test_data);

        /* Switch to direct mode to execute PP */
        spi_ctrl_setmode(test_data, CTRL_WRITEMODE, PP);

        flash_writel(test_data, my_page_addr + i * 4,
               make_be32(my_page_addr + i * 4));
    }

    /* Check what was written */
    read_page_mem(test_data, my_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, my_page_addr + i * 4);
    }

    flash_reset(test_data);
}

void aspeed_smc_test_read_status_reg(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint8_t r;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, RDSR);
    r = flash_readb(test_data, 0);
    spi_ctrl_stop_user(test_data);

    g_assert_cmphex(r & SR_WEL, ==, 0);
    g_assert(!qtest_qom_get_bool
            (test_data->s, test_data->node, "write-enable"));

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, RDSR);
    r = flash_readb(test_data, 0);
    spi_ctrl_stop_user(test_data);

    g_assert_cmphex(r & SR_WEL, ==, SR_WEL);
    g_assert(qtest_qom_get_bool
            (test_data->s, test_data->node, "write-enable"));

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, WRDI);
    flash_writeb(test_data, 0, RDSR);
    r = flash_readb(test_data, 0);
    spi_ctrl_stop_user(test_data);

    g_assert_cmphex(r & SR_WEL, ==, 0);
    g_assert(!qtest_qom_get_bool
            (test_data->s, test_data->node, "write-enable"));

    flash_reset(test_data);
}

void aspeed_smc_test_status_reg_write_protection(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint8_t r;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    /* default case: WP# is high and SRWD is low -> status register writable */
    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, WREN);
    /* test ability to write SRWD */
    flash_writeb(test_data, 0, WRSR);
    flash_writeb(test_data, 0, SRWD);
    flash_writeb(test_data, 0, RDSR);
    r = flash_readb(test_data, 0);
    spi_ctrl_stop_user(test_data);
    g_assert_cmphex(r & SRWD, ==, SRWD);

    /* WP# high and SRWD high -> status register writable */
    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, WREN);
    /* test ability to write SRWD */
    flash_writeb(test_data, 0, WRSR);
    flash_writeb(test_data, 0, 0);
    flash_writeb(test_data, 0, RDSR);
    r = flash_readb(test_data, 0);
    spi_ctrl_stop_user(test_data);
    g_assert_cmphex(r & SRWD, ==, 0);

    /* WP# low and SRWD low -> status register writable */
    qtest_set_irq_in(test_data->s, test_data->node, "WP#", 0, 0);
    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, WREN);
    /* test ability to write SRWD */
    flash_writeb(test_data, 0, WRSR);
    flash_writeb(test_data, 0, SRWD);
    flash_writeb(test_data, 0, RDSR);
    r = flash_readb(test_data, 0);
    spi_ctrl_stop_user(test_data);
    g_assert_cmphex(r & SRWD, ==, SRWD);

    /* WP# low and SRWD high -> status register NOT writable */
    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0 , WREN);
    /* test ability to write SRWD */
    flash_writeb(test_data, 0, WRSR);
    flash_writeb(test_data, 0, 0);
    flash_writeb(test_data, 0, RDSR);
    r = flash_readb(test_data, 0);
    spi_ctrl_stop_user(test_data);
    /* write is not successful */
    g_assert_cmphex(r & SRWD, ==, SRWD);

    qtest_set_irq_in(test_data->s, test_data->node, "WP#", 0, 1);
    flash_reset(test_data);
}

void aspeed_smc_test_write_block_protect(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t sector_size = 65536;
    uint32_t n_sectors = 512;

    spi_ce_ctrl(test_data, 1 << (CRTL_EXTENDED0 + test_data->cs));
    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    uint32_t bp_bits = 0b0;

    for (int i = 0; i < 16; i++) {
        bp_bits = ((i & 0b1000) << 3) | ((i & 0b0111) << 2);

        spi_ctrl_start_user(test_data);
        flash_writeb(test_data, 0, WREN);
        flash_writeb(test_data, 0, BULK_ERASE);
        flash_writeb(test_data, 0, WREN);
        flash_writeb(test_data, 0, WRSR);
        flash_writeb(test_data, 0, bp_bits);
        flash_writeb(test_data, 0, EN_4BYTE_ADDR);
        flash_writeb(test_data, 0, WREN);
        spi_ctrl_stop_user(test_data);

        uint32_t num_protected_sectors = i ? MIN(1 << (i - 1), n_sectors) : 0;
        uint32_t protection_start = n_sectors - num_protected_sectors;
        uint32_t protection_end = n_sectors;

        for (int sector = 0; sector < n_sectors; sector++) {
            uint32_t addr = sector * sector_size;

            assert_page_mem(test_data, addr, 0xffffffff);
            write_page_mem(test_data, addr, make_be32(0xabcdef12));

            uint32_t expected_value = protection_start <= sector
                                      && sector < protection_end
                                      ? 0xffffffff : 0xabcdef12;

            assert_page_mem(test_data, addr, expected_value);
        }
    }

    flash_reset(test_data);
}

void aspeed_smc_test_write_block_protect_bottom_bit(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t sector_size = 65536;
    uint32_t n_sectors = 512;

    spi_ce_ctrl(test_data, 1 << (CRTL_EXTENDED0 + test_data->cs));
    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    /* top bottom bit is enabled */
    uint32_t bp_bits = 0b00100 << 3;

    for (int i = 0; i < 16; i++) {
        bp_bits = (((i & 0b1000) | 0b0100) << 3) | ((i & 0b0111) << 2);

        spi_ctrl_start_user(test_data);
        flash_writeb(test_data, 0, WREN);
        flash_writeb(test_data, 0, BULK_ERASE);
        flash_writeb(test_data, 0, WREN);
        flash_writeb(test_data, 0, WRSR);
        flash_writeb(test_data, 0, bp_bits);
        flash_writeb(test_data, 0, EN_4BYTE_ADDR);
        flash_writeb(test_data, 0, WREN);
        spi_ctrl_stop_user(test_data);

        uint32_t num_protected_sectors = i ? MIN(1 << (i - 1), n_sectors) : 0;
        uint32_t protection_start = 0;
        uint32_t protection_end = num_protected_sectors;

        for (int sector = 0; sector < n_sectors; sector++) {
            uint32_t addr = sector * sector_size;

            assert_page_mem(test_data, addr, 0xffffffff);
            write_page_mem(test_data, addr, make_be32(0xabcdef12));

            uint32_t expected_value = protection_start <= sector
                                      && sector < protection_end
                                      ? 0xffffffff : 0xabcdef12;

            assert_page_mem(test_data, addr, expected_value);
        }
    }

    flash_reset(test_data);
}

void aspeed_smc_test_write_page_qpi(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t my_page_addr = test_data->page_addr;
    uint32_t some_page_addr = my_page_addr + FLASH_PAGE_SIZE;
    uint32_t page[FLASH_PAGE_SIZE / 4];
    uint32_t page_pattern[] = {
        0xebd8c134, 0x5da196bc, 0xae15e729, 0x5085ccdf
    };
    int i;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, EN_4BYTE_ADDR);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, PP);
    flash_writel(test_data, 0, make_be32(my_page_addr));

    /* Set QPI mode */
    spi_ctrl_set_io_mode(test_data, CTRL_IO_QUAD_IO);

    /* Fill the page pattern */
    for (i = 0; i < ARRAY_SIZE(page_pattern); i++) {
        flash_writel(test_data, 0, make_be32(page_pattern[i]));
    }

    /* Fill the page with its own addresses */
    for (; i < FLASH_PAGE_SIZE / 4; i++) {
        flash_writel(test_data, 0, make_be32(my_page_addr + i * 4));
    }

    /* Restore io mode */
    spi_ctrl_set_io_mode(test_data, 0);
    spi_ctrl_stop_user(test_data);

    /* Check what was written */
    read_page(test_data, my_page_addr, page);
    for (i = 0; i < ARRAY_SIZE(page_pattern); i++) {
        g_assert_cmphex(page[i], ==, page_pattern[i]);
    }
    for (; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, my_page_addr + i * 4);
    }

    /* Check some other page. It should be full of 0xff */
    read_page(test_data, some_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, 0xffffffff);
    }

    flash_reset(test_data);
}

static void read_page_mem_fast_read(const AspeedSMCTestData *data,
                                uint32_t addr, uint32_t *page)
{
    int i;

    spi_ctrl_set_fast_read(data, FAST_READ);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(flash_readl(data, addr + i * 4));
    }
}

void aspeed_smc_test_read_page_mem_fast_read(const void *data)
{
    test_read_page_mem(data, read_page_mem_fast_read);
}

static void read_page_fast_read(const AspeedSMCTestData *data,
                                uint32_t addr, uint32_t *page)
{
    int i;

    spi_ctrl_start_user(data);

    flash_writeb(data, 0, EN_4BYTE_ADDR);
    flash_writeb(data, 0, FAST_READ);
    flash_writel(data, 0, make_be32(addr));
    /* 1 dummy byte for standard SPI fast-read */
    flash_writeb(data, 0, 0x00);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(flash_readl(data, 0));
    }
    spi_ctrl_stop_user(data);
}

void aspeed_smc_test_write_page_fast_read(const void *data)
{
    test_write_page(data, read_page_fast_read);
}

static void read_page_mem_dor(const AspeedSMCTestData *data,
                              uint32_t addr, uint32_t *page)
{
    int i;

    spi_ctrl_set_fast_read(data, DOR);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(flash_readl(data, addr + i * 4));
    }
}

void aspeed_smc_test_read_page_mem_dor(const void *data)
{
    test_read_page_mem(data, read_page_mem_dor);
}

static void read_page_dor(const AspeedSMCTestData *data,
                          uint32_t addr, uint32_t *page)
{
    int i;

    spi_ctrl_start_user(data);

    flash_writeb(data, 0, EN_4BYTE_ADDR);
    flash_writeb(data, 0, DOR);
    flash_writel(data, 0, make_be32(addr));
    /* 1 dummy byte for standard SPI DOR */
    flash_writeb(data, 0, 0x00);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(flash_readl(data, 0));
    }
    spi_ctrl_stop_user(data);
}

void aspeed_smc_test_write_page_dor(const void *data)
{
    test_write_page(data, read_page_dor);
}

static void read_page_mem_qor(const AspeedSMCTestData *data,
                              uint32_t addr, uint32_t *page)
{
    int i;

    spi_ctrl_set_fast_read(data, QOR);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(flash_readl(data, addr + i * 4));
    }
}

void aspeed_smc_test_read_page_mem_qor(const void *data)
{
    test_read_page_mem(data, read_page_mem_qor);
}

static void read_page_qor(const AspeedSMCTestData *data,
                          uint32_t addr, uint32_t *page)
{
    int i;

    spi_ctrl_start_user(data);

    flash_writeb(data, 0, EN_4BYTE_ADDR);
    flash_writeb(data, 0, QOR);
    flash_writel(data, 0, make_be32(addr));
    /* 1 dummy byte for standard SPI QOR */
    flash_writeb(data, 0, 0x00);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(flash_readl(data, 0));
    }
    spi_ctrl_stop_user(data);
}

void aspeed_smc_test_write_page_qor(const void *data)
{
    test_write_page(data, read_page_qor);
}

void aspeed_smc_test_write_page_datafifo(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t my_page_addr = test_data->page_addr;
    uint32_t some_page_addr = my_page_addr + FLASH_PAGE_SIZE;
    uint32_t page[FLASH_PAGE_SIZE / 4];
    int i;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    /*
     * Send the complete user-mode transaction (opcode, address, data)
     * through the Data FIFO port.
     */
    spi_ctrl_start_user(test_data);
    datafifo_writeb(test_data, EN_4BYTE_ADDR);
    datafifo_writeb(test_data, WREN);
    datafifo_writeb(test_data, PP);
    datafifo_writel(test_data, make_be32(my_page_addr));

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        datafifo_writel(test_data, make_be32(my_page_addr + i * 4));
    }
    spi_ctrl_stop_user(test_data);

    /* Check what was written, using the regular read path */
    read_page(test_data, my_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, my_page_addr + i * 4);
    }

    /* Check some other page. It should be full of 0xff */
    read_page(test_data, some_page_addr, page);
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, 0xffffffff);
    }

    flash_reset(test_data);
}

void aspeed_smc_test_read_page_datafifo(const void *data)
{
    const AspeedSMCTestData *test_data = (const AspeedSMCTestData *)data;
    uint32_t my_page_addr = test_data->page_addr;
    uint32_t page[FLASH_PAGE_SIZE / 4];
    int i;

    spi_conf(test_data, 1 << (CONF_ENABLE_W0 + test_data->cs));

    /* Write the page the regular way */
    spi_ctrl_start_user(test_data);
    flash_writeb(test_data, 0, EN_4BYTE_ADDR);
    flash_writeb(test_data, 0, WREN);
    flash_writeb(test_data, 0, PP);
    flash_writel(test_data, 0, make_be32(my_page_addr));
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        flash_writel(test_data, 0, make_be32(my_page_addr + i * 4));
    }
    spi_ctrl_stop_user(test_data);

    /*
     * Read it back through the data FIFO port, again sending the whole
     * transaction (opcode, address, data) through it.
     */
    spi_ctrl_start_user(test_data);
    datafifo_writeb(test_data, EN_4BYTE_ADDR);
    datafifo_writeb(test_data, READ);
    datafifo_writel(test_data, make_be32(my_page_addr));
    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        page[i] = make_be32(datafifo_readl(test_data));
    }
    spi_ctrl_stop_user(test_data);

    for (i = 0; i < FLASH_PAGE_SIZE / 4; i++) {
        g_assert_cmphex(page[i], ==, my_page_addr + i * 4);
    }

    flash_reset(test_data);
}
