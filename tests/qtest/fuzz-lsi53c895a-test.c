/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * QTest fuzzer-generated testcase for LSI53C895A device
 *
 * Copyright (c) Red Hat
 */

#include "qemu/osdep.h"
#include "libqtest.h"

/*
 * This used to trigger a DMA reentrancy issue
 * leading to memory corruption bugs like stack
 * overflow or use-after-free
 * https://gitlab.com/qemu-project/qemu/-/issues/1563
 */
static void test_lsi_dma_reentrancy(void)
{
    QTestState *s;

    s = qtest_init("-M q35 -m 512M -nodefaults "
                   "-blockdev driver=null-co,node-name=null0 "
                   "-device lsi53c810 -device scsi-cd,drive=null0");

    qtest_outl(s, 0xcf8, 0x80000804); /* PCI Command Register */
    qtest_outw(s, 0xcfc, 0x7);        /* Enables accesses */
    qtest_outl(s, 0xcf8, 0x80000814); /* Memory Bar 1 */
    qtest_outl(s, 0xcfc, 0xff100000); /* Set MMIO Address*/
    qtest_outl(s, 0xcf8, 0x80000818); /* Memory Bar 2 */
    qtest_outl(s, 0xcfc, 0xff000000); /* Set RAM Address*/
    qtest_writel(s, 0xff000000, 0xc0000024);
    qtest_writel(s, 0xff000114, 0x00000080);
    qtest_writel(s, 0xff00012c, 0xff000000);
    qtest_writel(s, 0xff000004, 0xff000114);
    qtest_writel(s, 0xff000008, 0xff100014);
    qtest_writel(s, 0xff10002f, 0x000000ff);

    qtest_quit(s);
}

/*
 * This used to trigger a UAF in lsi_do_msgout()
 * https://gitlab.com/qemu-project/qemu/-/issues/972
 */
static void test_lsi_do_msgout_cancel_req(void)
{
    QTestState *s;

    if (sizeof(void *) == 4) {
        g_test_skip("memory size too big for 32-bit build");
        return;
    }

    s = qtest_init("-M q35 -m 2G -nodefaults "
                   "-device lsi53c895a,id=scsi "
                   "-device scsi-hd,drive=disk0 "
                   "-drive file=null-co://,id=disk0,if=none,format=raw");

    qtest_outl(s, 0xcf8, 0x80000810);
    qtest_outl(s, 0xcf8, 0xc000);
    qtest_outl(s, 0xcf8, 0x80000810);
    qtest_outw(s, 0xcfc, 0x7);
    qtest_outl(s, 0xcf8, 0x80000810);
    qtest_outl(s, 0xcfc, 0xc000);
    qtest_outl(s, 0xcf8, 0x80000804);
    qtest_outw(s, 0xcfc, 0x05);
    qtest_writeb(s, 0x69736c10, 0x08);
    qtest_writeb(s, 0x69736c13, 0x58);
    qtest_writeb(s, 0x69736c1a, 0x01);
    qtest_writeb(s, 0x69736c1b, 0x06);
    qtest_writeb(s, 0x69736c22, 0x01);
    qtest_writeb(s, 0x69736c23, 0x07);
    qtest_writeb(s, 0x69736c2b, 0x02);
    qtest_writeb(s, 0x69736c48, 0x08);
    qtest_writeb(s, 0x69736c4b, 0x58);
    qtest_writeb(s, 0x69736c52, 0x04);
    qtest_writeb(s, 0x69736c53, 0x06);
    qtest_writeb(s, 0x69736c5b, 0x02);
    qtest_outl(s, 0xc02d, 0x697300);
    qtest_writeb(s, 0x5a554662, 0x01);
    qtest_writeb(s, 0x5a554663, 0x07);
    qtest_writeb(s, 0x5a55466a, 0x10);
    qtest_writeb(s, 0x5a55466b, 0x22);
    qtest_writeb(s, 0x5a55466c, 0x5a);
    qtest_writeb(s, 0x5a55466d, 0x5a);
    qtest_writeb(s, 0x5a55466e, 0x34);
    qtest_writeb(s, 0x5a55466f, 0x5a);
    qtest_writeb(s, 0x5a345a5a, 0x77);
    qtest_writeb(s, 0x5a345a5b, 0x55);
    qtest_writeb(s, 0x5a345a5c, 0x51);
    qtest_writeb(s, 0x5a345a5d, 0x27);
    qtest_writeb(s, 0x27515577, 0x41);
    qtest_outl(s, 0xc02d, 0x5a5500);
    qtest_writeb(s, 0x364001d0, 0x08);
    qtest_writeb(s, 0x364001d3, 0x58);
    qtest_writeb(s, 0x364001da, 0x01);
    qtest_writeb(s, 0x364001db, 0x26);
    qtest_writeb(s, 0x364001dc, 0x0d);
    qtest_writeb(s, 0x364001dd, 0xae);
    qtest_writeb(s, 0x364001de, 0x41);
    qtest_writeb(s, 0x364001df, 0x5a);
    qtest_writeb(s, 0x5a41ae0d, 0xf8);
    qtest_writeb(s, 0x5a41ae0e, 0x36);
    qtest_writeb(s, 0x5a41ae0f, 0xd7);
    qtest_writeb(s, 0x5a41ae10, 0x36);
    qtest_writeb(s, 0x36d736f8, 0x0c);
    qtest_writeb(s, 0x36d736f9, 0x80);
    qtest_writeb(s, 0x36d736fa, 0x0d);
    qtest_outl(s, 0xc02d, 0x364000);

    qtest_quit(s);
}

/*
 * This used to trigger the assert in lsi_do_dma()
 * https://bugs.launchpad.net/qemu/+bug/697510
 * https://bugs.launchpad.net/qemu/+bug/1905521
 * https://bugs.launchpad.net/qemu/+bug/1908515
 */
static void test_lsi_do_dma_empty_queue(void)
{
    QTestState *s;

    s = qtest_init("-M q35 -nographic -monitor none -serial none "
                   "-drive if=none,id=drive0,"
                            "file=null-co://,file.read-zeroes=on,format=raw "
                   "-device lsi53c895a,id=scsi0 "
                   "-device scsi-hd,drive=drive0,"
                            "bus=scsi0.0,channel=0,scsi-id=0,lun=0");
    qtest_outl(s, 0xcf8, 0x80001814);
    qtest_outl(s, 0xcfc, 0xe1068000);
    qtest_outl(s, 0xcf8, 0x80001818);
    qtest_outl(s, 0xcf8, 0x80001804);
    qtest_outw(s, 0xcfc, 0x7);
    qtest_outl(s, 0xcf8, 0x80002010);

    qtest_writeb(s, 0xe106802e, 0xff); /* Fill DSP bits 16-23 */
    qtest_writeb(s, 0xe106802f, 0xff); /* Fill DSP bits 24-31: trigger SCRIPT */

    qtest_quit(s);
}

static void lsi_write_dsp(QTestState *s, uint64_t mmio, uint32_t dsp)
{
    qtest_writeb(s, mmio + 0x2c, dsp & 0xff);
    qtest_writeb(s, mmio + 0x2d, (dsp >> 8) & 0xff);
    qtest_writeb(s, mmio + 0x2e, (dsp >> 16) & 0xff);
    qtest_writeb(s, mmio + 0x2f, (dsp >> 24) & 0xff);
}

/*
 * Verify register 0x08 (SFBR) readback, STIME1 general-purpose timer
 * readback/expiry/cancel (80 MHz 100 us base), and ISTAT0.SRST resetting
 * operating registers while preserving DCNTL.COM and PCI configuration
 * space.
 */
static void test_lsi_reg_srst_sfbr_stime1(void)
{
    QTestState *s;
    const uint64_t mmio = 0xff100000;

    s = qtest_init("-M q35 -m 64M -nodefaults "
                   "-device lsi53c895a,addr=0x1");

    qtest_outl(s, 0xcf8, 0x80000814); /* PCI BAR1 (MMIO) */
    qtest_outl(s, 0xcfc, mmio);
    qtest_outl(s, 0xcf8, 0x80000804); /* PCI Command Register */
    qtest_outw(s, 0xcfc, 0x0007);     /* Enable I/O, Memory, Bus Master */

    /* SFBR (0x08) reads back written value rather than 0x00 */
    qtest_writeb(s, mmio + 0x08, 0x5a);
    g_assert_cmphex(qtest_readb(s, mmio + 0x08), ==, 0x5a);

    /*
     * STIME1 (0x49) stores value and fires SIST1.GEN after the 80 MHz
     * period elapses: GENSF | GEN=4 -> 800 us * 16 = 12.8 ms (discriminates
     * from 16.0 ms under the older 40 MHz 125 us base).
     */
    qtest_writeb(s, mmio + 0x49, 0x24);
    g_assert_cmphex(qtest_readb(s, mmio + 0x49), ==, 0x24);
    g_assert_cmphex(qtest_readb(s, mmio + 0x43) & 0x02, ==, 0x00);
    qtest_clock_step(s, 10000000); /* 10 ms: must not have expired yet */
    g_assert_cmphex(qtest_readb(s, mmio + 0x43) & 0x02, ==, 0x00);
    qtest_clock_step(s, 4000000);  /* 14 ms total (< 16 ms): expired */
    g_assert_cmphex(qtest_readb(s, mmio + 0x43) & 0x02, ==, 0x02);

    /* Clearing STIME1 disarms timer and reads back 0x00 */
    qtest_writeb(s, mmio + 0x49, 0x00);
    g_assert_cmphex(qtest_readb(s, mmio + 0x49), ==, 0x00);

    /* ISTAT0.SRST resets operating registers, keeps DCNTL.COM and PCI BARs */
    qtest_writeb(s, mmio + 0x38, 0x12); /* DMODE */
    qtest_writeb(s, mmio + 0x3b, 0x11); /* DCNTL: SSM | COM */
    qtest_writeb(s, mmio + 0x49, 0x25); /* STIME1: GENSF | GEN=5 -> 25.6 ms */
    qtest_writeb(s, mmio + 0x14, 0x40); /* ISTAT0.SRST */

    qtest_outl(s, 0xcf8, 0x80000814);
    g_assert_cmphex(qtest_inl(s, 0xcfc), ==, mmio);
    qtest_outl(s, 0xcf8, 0x80000804);
    g_assert_cmphex(qtest_inw(s, 0xcfc) & 0x0007, ==, 0x0007);

    g_assert_cmphex(qtest_readb(s, mmio + 0x14), ==, 0x00);
    g_assert_cmphex(qtest_readb(s, mmio + 0x38), ==, 0x00);
    g_assert_cmphex(qtest_readb(s, mmio + 0x3b), ==, 0x01);
    g_assert_cmphex(qtest_readb(s, mmio + 0x49), ==, 0x00);

    /* SRST stopped gp_timer, so advancing virtual time must not raise GEN */
    qtest_clock_step(s, 60000000);
    g_assert_cmphex(qtest_readb(s, mmio + 0x43) & 0x02, ==, 0x00);

    qtest_quit(s);
}

/*
 * Verify that Select stops SCRIPTS immediately while SIST1.STO is already
 * latched (with SIEN1.STO masked), and that SCRIPTS resumes normally once
 * the driver reads SIST1 to clear STO.
 */
static void test_lsi_select_latched_sto(void)
{
    QTestState *s;
    const uint64_t mmio = 0xff100000;

    s = qtest_init("-M q35 -m 64M -nodefaults "
                   "-device lsi53c895a,addr=0x1");

    qtest_outl(s, 0xcf8, 0x80000814); /* PCI BAR1 (MMIO) */
    qtest_outl(s, 0xcfc, mmio);
    qtest_outl(s, 0xcf8, 0x80000804); /* PCI Command Register */
    qtest_outw(s, 0xcfc, 0x0007);     /* Enable I/O, Memory, Bus Master */

    /* Keep STO masked in SIEN1 */
    qtest_writeb(s, mmio + 0x41, 0x00);

    /* Script at 0x10000: Select absent target 2, followed by INT */
    qtest_writel(s, 0x10000, 0x40020000);
    qtest_writel(s, 0x10004, 0x00000000);
    qtest_writel(s, 0x10008, 0x98080000);
    qtest_writel(s, 0x1000c, 0x00000000);

    lsi_write_dsp(s, mmio, 0x10000);
    g_assert_cmphex(qtest_readb(s, mmio + 0x15) & 0x02, ==, 0x00);
    g_assert_cmphex(qtest_readb(s, mmio + 0x0c) & 0x04, ==, 0x00);
    g_assert_cmphex(qtest_readb(s, mmio + 0x06), ==, 0x02);

    /*
     * Without reading SIST1, run a new Select (target 1) + INT script at
     * 0x10020. Select must stop immediately on the latched SIST1.STO
     * without updating SDID or reaching INT at 0x10028.
     */
    qtest_writel(s, 0x10020, 0x40010000);
    qtest_writel(s, 0x10024, 0x00000000);
    qtest_writel(s, 0x10028, 0x98080000);
    qtest_writel(s, 0x1002c, 0x00000000);

    lsi_write_dsp(s, mmio, 0x10020);
    g_assert_cmphex(qtest_readb(s, mmio + 0x15) & 0x02, ==, 0x00);
    g_assert_cmphex(qtest_readb(s, mmio + 0x0c) & 0x04, ==, 0x00);
    g_assert_cmphex(qtest_readb(s, mmio + 0x06), ==, 0x02);
    g_assert_cmphex(qtest_readb(s, mmio + 0x2c), ==, 0x28);

    /* Reading SIST1 acknowledges and clears STO; INT now raises DSTAT.SIR */
    g_assert_cmphex(qtest_readb(s, mmio + 0x43) & 0x04, ==, 0x04);
    lsi_write_dsp(s, mmio, 0x10028);
    g_assert_cmphex(qtest_readb(s, mmio + 0x0c) & 0x04, ==, 0x04);

    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (!qtest_has_device("lsi53c895a")) {
        return 0;
    }

    qtest_add_func("fuzz/lsi53c895a/lsi_do_dma_empty_queue",
                   test_lsi_do_dma_empty_queue);

    qtest_add_func("fuzz/lsi53c895a/lsi_do_msgout_cancel_req",
                   test_lsi_do_msgout_cancel_req);

    qtest_add_func("fuzz/lsi53c895a/lsi_dma_reentrancy",
                   test_lsi_dma_reentrancy);

    qtest_add_func("fuzz/lsi53c895a/reg_srst_sfbr_stime1",
                   test_lsi_reg_srst_sfbr_stime1);

    qtest_add_func("fuzz/lsi53c895a/select_latched_sto",
                   test_lsi_select_latched_sto);

    return g_test_run();
}
