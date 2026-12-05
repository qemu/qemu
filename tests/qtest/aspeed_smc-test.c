/*
 * QTest testcase for the M25P80 Flash (Using the Aspeed SPI
 * Controller)
 *
 * Copyright (C) 2016 IBM Corp.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"
#include "qemu/bitops.h"
#include "aspeed-smc-utils.h"

static void test_palmetto_bmc(AspeedSMCTestData *data)
{
    int ret;
    int fd;

    fd = g_file_open_tmp("qtest.m25p80.n25q256a.XXXXXX", &data->tmp_path, NULL);
    g_assert(fd >= 0);
    ret = ftruncate(fd, 32 * 1024 * 1024);
    g_assert(ret == 0);
    close(fd);

    data->s = qtest_initf("-m 256 -machine palmetto-bmc "
                          "-drive file=%s,format=raw,if=mtd",
                          data->tmp_path);

    /* fmc cs0 with n25q256a flash */
    data->flash_base = 0x20000000;
    data->spi_base = 0x1E620000;
    data->jedec_id = 0x20ba19;
    data->cs = 0;
    data->node = "/machine/soc/fmc/ssi.0/child[0]";
    /* beyond 16MB */
    data->page_addr = 0x14000 * FLASH_PAGE_SIZE;

    qtest_add_data_func("/ast2400/smc/read_jedec",
                        data, aspeed_smc_test_read_jedec);
    qtest_add_data_func("/ast2400/smc/erase_sector",
                        data, aspeed_smc_test_erase_sector);
    qtest_add_data_func("/ast2400/smc/erase_all",
                        data, aspeed_smc_test_erase_all);
    qtest_add_data_func("/ast2400/smc/write_page",
                        data, aspeed_smc_test_write_page);
    qtest_add_data_func("/ast2400/smc/read_page_mem",
                        data, aspeed_smc_test_read_page_mem);
    qtest_add_data_func("/ast2400/smc/write_page_mem",
                        data, aspeed_smc_test_write_page_mem);
    qtest_add_data_func("/ast2400/smc/read_status_reg",
                        data, aspeed_smc_test_read_status_reg);
    qtest_add_data_func("/ast2400/smc/status_reg_write_protection",
                        data, aspeed_smc_test_status_reg_write_protection);
    qtest_add_data_func("/ast2400/smc/read_page_mem_fast_read",
                        data, aspeed_smc_test_read_page_mem_fast_read);
    qtest_add_data_func("/ast2400/smc/write_page_fast_read",
                        data, aspeed_smc_test_write_page_fast_read);
    qtest_add_data_func("/ast2400/smc/read_page_mem_dor",
                        data, aspeed_smc_test_read_page_mem_dor);
    qtest_add_data_func("/ast2400/smc/write_page_dor",
                        data, aspeed_smc_test_write_page_dor);
    qtest_add_data_func("/ast2400/smc/read_page_mem_qor",
                        data, aspeed_smc_test_read_page_mem_qor);
    qtest_add_data_func("/ast2400/smc/write_page_qor",
                        data, aspeed_smc_test_write_page_qor);
    /*
     * Block protect tests must be run last because the block protect
     * state is not cleared by reset_memory() and silently prevents
     * subsequent flash writes.
     */
    qtest_add_data_func("/ast2400/smc/write_block_protect",
                        data, aspeed_smc_test_write_block_protect);
    qtest_add_data_func("/ast2400/smc/write_block_protect_bottom_bit",
                        data, aspeed_smc_test_write_block_protect_bottom_bit);
}

static void test_ast2500_evb(AspeedSMCTestData *data)
{
    int ret;
    int fd;

    fd = g_file_open_tmp("qtest.m25p80.mx25l25635e.XXXXXX",
                         &data->tmp_path, NULL);
    g_assert(fd >= 0);
    ret = ftruncate(fd, 32 * 1024 * 1024);
    g_assert(ret == 0);
    close(fd);

    data->s = qtest_initf("-machine ast2500-evb "
                          "-drive file=%s,format=raw,if=mtd",
                          data->tmp_path);

    /* fmc cs0 with mx25l25635e flash */
    data->flash_base = 0x20000000;
    data->spi_base = 0x1E620000;
    data->jedec_id = 0xc22019;
    data->cs = 0;
    data->node = "/machine/soc/fmc/ssi.0/child[0]";
    /* beyond 16MB */
    data->page_addr = 0x14000 * FLASH_PAGE_SIZE;

    qtest_add_data_func("/ast2500/smc/read_jedec",
                        data, aspeed_smc_test_read_jedec);
    qtest_add_data_func("/ast2500/smc/erase_sector",
                        data, aspeed_smc_test_erase_sector);
    qtest_add_data_func("/ast2500/smc/erase_all",
                        data, aspeed_smc_test_erase_all);
    qtest_add_data_func("/ast2500/smc/write_page",
                        data, aspeed_smc_test_write_page);
    qtest_add_data_func("/ast2500/smc/read_page_mem",
                        data, aspeed_smc_test_read_page_mem);
    qtest_add_data_func("/ast2500/smc/write_page_mem",
                        data, aspeed_smc_test_write_page_mem);
    qtest_add_data_func("/ast2500/smc/read_status_reg",
                        data, aspeed_smc_test_read_status_reg);
    qtest_add_data_func("/ast2500/smc/write_page_qpi",
                        data, aspeed_smc_test_write_page_qpi);
    qtest_add_data_func("/ast2500/smc/read_page_mem_fast_read",
                        data, aspeed_smc_test_read_page_mem_fast_read);
    qtest_add_data_func("/ast2500/smc/write_page_fast_read",
                        data, aspeed_smc_test_write_page_fast_read);
    qtest_add_data_func("/ast2500/smc/read_page_mem_dor",
                        data, aspeed_smc_test_read_page_mem_dor);
    qtest_add_data_func("/ast2500/smc/write_page_dor",
                        data, aspeed_smc_test_write_page_dor);
    qtest_add_data_func("/ast2500/smc/read_page_mem_qor",
                        data, aspeed_smc_test_read_page_mem_qor);
    qtest_add_data_func("/ast2500/smc/write_page_qor",
                        data, aspeed_smc_test_write_page_qor);
}

static void test_ast2600_evb(AspeedSMCTestData *data)
{
    int ret;
    int fd;

    fd = g_file_open_tmp("qtest.m25p80.mx66u51235f.XXXXXX",
                         &data->tmp_path, NULL);
    g_assert(fd >= 0);
    ret = ftruncate(fd, 64 * 1024 * 1024);
    g_assert(ret == 0);
    close(fd);

    data->s = qtest_initf("-machine ast2600-evb "
                          "-drive file=%s,format=raw,if=mtd",
                          data->tmp_path);

    /* fmc cs0 with w25q512jv flash */
    data->flash_base = 0x20000000;
    data->spi_base = 0x1E620000;
    data->jedec_id = 0xef4020;
    data->cs = 0;
    data->node = "/machine/soc/fmc/ssi.0/child[0]";
    /* beyond 16MB */
    data->page_addr = 0x14000 * FLASH_PAGE_SIZE;

    qtest_add_data_func("/ast2600/smc/read_jedec",
                        data, aspeed_smc_test_read_jedec);
    qtest_add_data_func("/ast2600/smc/erase_sector",
                        data, aspeed_smc_test_erase_sector);
    qtest_add_data_func("/ast2600/smc/erase_all",
                        data, aspeed_smc_test_erase_all);
    qtest_add_data_func("/ast2600/smc/write_page",
                        data, aspeed_smc_test_write_page);
    qtest_add_data_func("/ast2600/smc/read_page_mem",
                        data, aspeed_smc_test_read_page_mem);
    qtest_add_data_func("/ast2600/smc/write_page_mem",
                        data, aspeed_smc_test_write_page_mem);
    qtest_add_data_func("/ast2600/smc/read_status_reg",
                        data, aspeed_smc_test_read_status_reg);
    qtest_add_data_func("/ast2600/smc/write_page_qpi",
                        data, aspeed_smc_test_write_page_qpi);
    qtest_add_data_func("/ast2600/smc/read_page_mem_fast_read",
                        data, aspeed_smc_test_read_page_mem_fast_read);
    qtest_add_data_func("/ast2600/smc/write_page_fast_read",
                        data, aspeed_smc_test_write_page_fast_read);
    qtest_add_data_func("/ast2600/smc/read_page_mem_dor",
                        data, aspeed_smc_test_read_page_mem_dor);
    qtest_add_data_func("/ast2600/smc/write_page_dor",
                        data, aspeed_smc_test_write_page_dor);
    qtest_add_data_func("/ast2600/smc/read_page_mem_qor",
                        data, aspeed_smc_test_read_page_mem_qor);
    qtest_add_data_func("/ast2600/smc/write_page_qor",
                        data, aspeed_smc_test_write_page_qor);
}

static void test_ast1030_evb(AspeedSMCTestData *data)
{
    int ret;
    int fd;

    fd = g_file_open_tmp("qtest.m25p80.w25q80bl.XXXXXX",
                         &data->tmp_path, NULL);
    g_assert(fd >= 0);
    ret = ftruncate(fd, 1 * 1024 * 1024);
    g_assert(ret == 0);
    close(fd);

    data->s = qtest_initf("-machine ast1030-evb "
                          "-drive file=%s,format=raw,if=mtd",
                          data->tmp_path);

    /* fmc cs0 with w25q80bl flash */
    data->flash_base = 0x80000000;
    data->spi_base = 0x7E620000;
    data->jedec_id = 0xef4014;
    data->cs = 0;
    data->node = "/machine/soc/fmc/ssi.0/child[0]";
    /* beyond 512KB */
    data->page_addr = 0x800 * FLASH_PAGE_SIZE;

    qtest_add_data_func("/ast1030/smc/read_jedec",
                        data, aspeed_smc_test_read_jedec);
    qtest_add_data_func("/ast1030/smc/erase_sector",
                        data, aspeed_smc_test_erase_sector);
    qtest_add_data_func("/ast1030/smc/erase_all",
                        data, aspeed_smc_test_erase_all);
    qtest_add_data_func("/ast1030/smc/write_page",
                        data, aspeed_smc_test_write_page);
    qtest_add_data_func("/ast1030/smc/read_page_mem",
                        data, aspeed_smc_test_read_page_mem);
    qtest_add_data_func("/ast1030/smc/write_page_mem",
                        data, aspeed_smc_test_write_page_mem);
    qtest_add_data_func("/ast1030/smc/read_status_reg",
                        data, aspeed_smc_test_read_status_reg);
    qtest_add_data_func("/ast1030/smc/write_page_qpi",
                        data, aspeed_smc_test_write_page_qpi);
    qtest_add_data_func("/ast1030/smc/read_page_mem_fast_read",
                        data, aspeed_smc_test_read_page_mem_fast_read);
    qtest_add_data_func("/ast1030/smc/write_page_fast_read",
                        data, aspeed_smc_test_write_page_fast_read);
    qtest_add_data_func("/ast1030/smc/read_page_mem_dor",
                        data, aspeed_smc_test_read_page_mem_dor);
    qtest_add_data_func("/ast1030/smc/write_page_dor",
                        data, aspeed_smc_test_write_page_dor);
    qtest_add_data_func("/ast1030/smc/read_page_mem_qor",
                        data, aspeed_smc_test_read_page_mem_qor);
    qtest_add_data_func("/ast1030/smc/write_page_qor",
                        data, aspeed_smc_test_write_page_qor);
}

static void test_ast1040_evb(AspeedSMCTestData *data)
{
    int ret;
    int fd;

    fd = g_file_open_tmp("qtest.m25p80.w25q33pw.XXXXXX",
                         &data->tmp_path, NULL);
    g_assert(fd >= 0);
    ret = ftruncate(fd, 4 * 1024 * 1024);
    g_assert(ret == 0);
    close(fd);

    data->s = qtest_initf("-machine ast1040-evb "
                          "-device w25q33pw,bus=ssi.0,cs=0x0,drive=fmc0 "
                          "-blockdev node-name=fmc0,driver=file,filename=%s",
                          data->tmp_path);

    /* fmc cs0 with w25q33pw flash */
    data->flash_base = 0x80000000;
    data->spi_base = 0x74000000;
    data->jedec_id = 0xef6016;
    data->cs = 0;
    data->node = "/machine/soc/fmc/ssi.0/child[0]";
    /* beyond 512KB */
    data->page_addr = 0x800 * FLASH_PAGE_SIZE;

    qtest_add_data_func("/ast1040/smc/read_jedec",
                        data, aspeed_smc_test_read_jedec);
    qtest_add_data_func("/ast1040/smc/erase_sector",
                        data, aspeed_smc_test_erase_sector);
    qtest_add_data_func("/ast1040/smc/erase_all",
                        data, aspeed_smc_test_erase_all);
    qtest_add_data_func("/ast1040/smc/write_page",
                        data, aspeed_smc_test_write_page);
    qtest_add_data_func("/ast1040/smc/read_page_mem",
                        data, aspeed_smc_test_read_page_mem);
    qtest_add_data_func("/ast1040/smc/write_page_mem",
                        data, aspeed_smc_test_write_page_mem);
    qtest_add_data_func("/ast1040/smc/read_status_reg",
                        data, aspeed_smc_test_read_status_reg);
    qtest_add_data_func("/ast1040/smc/write_page_qpi",
                        data, aspeed_smc_test_write_page_qpi);
    qtest_add_data_func("/ast1040/smc/read_page_mem_fast_read",
                        data, aspeed_smc_test_read_page_mem_fast_read);
    qtest_add_data_func("/ast1040/smc/write_page_fast_read",
                        data, aspeed_smc_test_write_page_fast_read);
    qtest_add_data_func("/ast1040/smc/read_page_mem_dor",
                        data, aspeed_smc_test_read_page_mem_dor);
    qtest_add_data_func("/ast1040/smc/write_page_dor",
                        data, aspeed_smc_test_write_page_dor);
    qtest_add_data_func("/ast1040/smc/read_page_mem_qor",
                        data, aspeed_smc_test_read_page_mem_qor);
    qtest_add_data_func("/ast1040/smc/write_page_qor",
                        data, aspeed_smc_test_write_page_qor);
}

static void init_flash(AspeedSMCTestData *data, const char *model,
                       uint32_t page_addr, const char *options)
{
    *data = (AspeedSMCTestData) {
        .flash_base = 0x20000000,
        .spi_base = 0x1E620000,
        .page_addr = page_addr,
    };
    data->s = qtest_initf("-machine ast2500-evb,fmc-model=%s %s", model,
                         options ?: "");
}

static void test_flash_aai(void)
{
    AspeedSMCTestData data;

    init_flash(&data, "sst25vf040b", 0x1000, NULL);
    aspeed_smc_test_aai_program(&data);
    qtest_quit(data.s);
}

typedef struct FlashPageTestData {
    const char *model;
    uint32_t page_size;
    unsigned int addr_len;
    uint32_t page_addr;
    const char *options;
} FlashPageTestData;

static void test_flash_page_program(const void *opaque)
{
    const FlashPageTestData *test = opaque;
    AspeedSMCTestData data;

    init_flash(&data, test->model, test->page_addr, test->options);
    aspeed_smc_test_page_program(&data, test->page_size, test->addr_len);
    qtest_quit(data.s);
}

int main(int argc, char **argv)
{
    static const FlashPageTestData page_program_models[] = {
        /* Exercise four-byte addressing at 20 MiB */
        { "s25fl512s", 512, 4, 0x1400000, NULL },
        { "at25128a-nonjedec", 64, 2, 0x1000, NULL },
        { "at26f004", 1, 3, 0x1000, NULL },
        { "sst25vf040b", 1, 3, 0x1000, NULL },
        { "s25fs512s", 256, 3, 0x1000,
          "-global s25fs512s.spansion-cr3nv=0x2" },
        { "s25fs512s", 512, 3, 0x1000,
          "-global s25fs512s.spansion-cr3nv=0x12" },
    };
    AspeedSMCTestData palmetto_data;
    AspeedSMCTestData ast2500_evb_data;
    AspeedSMCTestData ast2600_evb_data;
    AspeedSMCTestData ast1030_evb_data;
    AspeedSMCTestData ast1040_evb_data;
    int ret;

    g_test_init(&argc, &argv, NULL);

    test_palmetto_bmc(&palmetto_data);
    test_ast2500_evb(&ast2500_evb_data);
    test_ast2600_evb(&ast2600_evb_data);
    test_ast1030_evb(&ast1030_evb_data);
    test_ast1040_evb(&ast1040_evb_data);

    qtest_add_func("/m25p80/sst25vf040b/aai", test_flash_aai);
    for (int i = 0; i < ARRAY_SIZE(page_program_models); i++) {
        const FlashPageTestData *test = &page_program_models[i];
        g_autofree char *path = g_strdup_printf("/m25p80/%s/page-program-%u",
                                               test->model, test->page_size);

        qtest_add_data_func(path, test, test_flash_page_program);
    }
    ret = g_test_run();

    qtest_quit(palmetto_data.s);
    qtest_quit(ast2500_evb_data.s);
    qtest_quit(ast2600_evb_data.s);
    qtest_quit(ast1030_evb_data.s);
    qtest_quit(ast1040_evb_data.s);
    unlink(palmetto_data.tmp_path);
    unlink(ast2500_evb_data.tmp_path);
    unlink(ast2600_evb_data.tmp_path);
    unlink(ast1030_evb_data.tmp_path);
    unlink(ast1040_evb_data.tmp_path);
    g_free(palmetto_data.tmp_path);
    g_free(ast2500_evb_data.tmp_path);
    g_free(ast2600_evb_data.tmp_path);
    g_free(ast1030_evb_data.tmp_path);
    g_free(ast1040_evb_data.tmp_path);

    return ret;
}
