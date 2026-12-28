/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Real FMSS state, no executing firmware or generated NAND fixture. */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define FMSS 0x38a00000ULL
#define RAM 0x08010000ULL
static char *rom_path, *nor_path, *nand_path;

static QTestState *start_board_with(const char *overlay)
{
    return qtest_initf("-machine iPod-Touch,bootrom=%s,nor=%s,nand=%s,nandrw=%s "
                       "-display none -audio driver=none -nic none -d unimp",
                       rom_path, nor_path, nand_path, overlay);
}

static QTestState *start_board(char **overlay)
{
    *overlay = g_dir_make_tmp("fmss-overlay-XXXXXX", NULL);
    return qtest_initf("-machine iPod-Touch,bootrom=%s,nor=%s,nand=%s,nandrw=%s "
                       "-display none -audio driver=none -nic none -d unimp",
                       rom_path, nor_path, nand_path, *overlay);
}

static bool migrate(QTestState *qts, char **saved)
{
    g_autofree char *state = NULL;
    g_autofree char *uri = NULL;
    int fd = g_file_open_tmp("fmss-snapshot-XXXXXX", &state, NULL);
    bool completed = false;
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", state);
    qtest_qmp_assert_success(qts, "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    for (unsigned i = 0; i < 10000; i++) {
        QDict *reply = qtest_qmp(qts, "{ 'execute': 'query-migrate' }");
        QDict *result = qdict_get_qdict(reply, "return");
        const char *status = qdict_get_try_str(result, "status");
        if (status && (!strcmp(status, "completed") || !strcmp(status, "failed"))) {
            completed = !strcmp(status, "completed");
            qobject_unref(reply);
            if (completed && saved) {
                *saved = g_steal_pointer(&state);
            } else {
                unlink(state);
            }
            return completed;
        }
        qobject_unref(reply);
        g_usleep(1000);
    }
    g_assert_not_reached();
    return false;
}

static void expect_startup_failure(char **argv, const char *error_text)
{
    GPid pid;
    int status, errfd;
    bool exited = false;
    g_assert_true(g_spawn_async_with_pipes(NULL, argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD,
                 NULL, NULL, &pid, NULL, NULL, &errfd, NULL));
    for (unsigned i = 0; i < 2000; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) {
            exited = true;
            break;
        }
        g_usleep(1000);
    }
    if (!exited) {
        kill(pid, SIGTERM);
        waitpid(pid, &status, 0);
    }
    char message[4096] = { 0 };
    ssize_t n = read(errfd, message, sizeof(message) - 1);
    close(errfd);
    g_spawn_close_pid(pid);
    g_assert_true(exited);
    g_assert_cmpint(n, >, 0);
    g_assert_true(WIFEXITED(status) && WEXITSTATUS(status) != 0);
    if (!strstr(message, error_text)) {
        g_test_message("Unexpected QEMU startup error: %s", message);
    }
    g_assert_nonnull(strstr(message, error_text));
}

static void snapshot_mode_mismatch(void)
{
    char *overlay;
    g_autofree char *state = NULL;
    g_setenv("FMSS_PHYSICAL", "1", true);
    g_unsetenv("FMSS_ERASE");
    QTestState *qts = start_board(&overlay);
    g_assert_true(migrate(qts, &state));
    qtest_quit(qts);
    g_unsetenv("FMSS_PHYSICAL");
    g_autofree char *machine = g_strdup_printf(
        "iPod-Touch,bootrom=%s,nor=%s,nand=%s,nandrw=%s",
        rom_path, nor_path, nand_path, overlay);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    char *argv[] = { getenv("QTEST_QEMU_BINARY"), "-machine", machine,
        "-accel", "qtest", "-incoming", uri, "-S", "-display", "none",
        "-audio", "driver=none", "-nic", "none", "-monitor", "none",
        "-serial", "none", NULL };
    expect_startup_failure(argv, "FMSS startup read/write modes differ");
    unlink(state);
    rmdir(overlay);
    g_free(overlay);
    g_setenv("FMSS_PHYSICAL", "1", true);
}

/* The transfer runs while the program does, its host I/O off the BQL: start the program (CSCTRL go), wait for its
 * completion (CSIRQ bit 0) as the drivers do, and acknowledge it. */
static void complete_transfer(QTestState *qts)
{
    qtest_writel(qts, RAM + 0x4800, 0);             /* an empty program */
    qtest_writel(qts, RAM + 0x4804, 0);
    qtest_writel(qts, FMSS + 0xc04, RAM + 0x4800);
    qtest_writel(qts, FMSS + 0xc00, 1);
    for (unsigned i = 0; !(qtest_readl(qts, FMSS + 0xc0c) & 1); i++) {
        g_assert_cmpuint(i, <, 100000);
        qtest_clock_step(qts, 1000);
    }
    qtest_writel(qts, FMSS + 0xc0c, 1);
    qtest_writel(qts, FMSS + 0xc00, 0);
}

static void program(QTestState *qts, unsigned cs, unsigned page,
                    const uint8_t *data, const uint8_t *spare)
{
    qtest_memwrite(qts, RAM + 0x10000, data, 4096);
    qtest_memwrite(qts, RAM + 0x2000, spare, 12);
    qtest_writel(qts, RAM, 1u << cs);
    qtest_writel(qts, RAM + 4, page);
    qtest_writel(qts, RAM + 8, 0);
    qtest_writel(qts, RAM + 0x1000, RAM + 0x10000);
    qtest_writel(qts, RAM + 0x1004, RAM + 0x10800);
    qtest_writel(qts, FMSS + 0xd10, RAM);
    qtest_writel(qts, FMSS + 0xd20, RAM + 0x1000);
    qtest_writel(qts, FMSS + 0xd1c, RAM + 0x2000);
    qtest_writel(qts, FMSS + 0xd30, 0xa02);
    qtest_writel(qts, FMSS + 0xd38, 1);
    complete_transfer(qts);
}

static void read_page(QTestState *qts, unsigned cs, unsigned page,
                      uint8_t *data, uint8_t *spare)
{
    qtest_writel(qts, RAM + 0x80, page);
    qtest_writel(qts, RAM + 0x84, 1u << cs);
    qtest_writel(qts, RAM + 0x1800, RAM + 0x30000);
    qtest_writel(qts, RAM + 0x1804, RAM + 0x30800);
    qtest_writel(qts, FMSS + 0xd0c, RAM + 0x80);
    qtest_writel(qts, FMSS + 0xd10, RAM + 0x84);
    qtest_writel(qts, FMSS + 0xd18, 1);
    qtest_writel(qts, FMSS + 0xd20, RAM + 0x1800);
    qtest_writel(qts, FMSS + 0xd1c, RAM + 0x2800);
    qtest_writel(qts, FMSS + 0xd30, 0xa01);
    qtest_writel(qts, FMSS + 0xd38, 1);
    complete_transfer(qts);
    qtest_memread(qts, RAM + 0x30000, data, 4096);
    qtest_memread(qts, RAM + 0x2800, spare, 12);
}


/* These are the controller's 12 visible metadata bytes, not raw NAND OOB. */
static void assert_blank(const uint8_t *data, const uint8_t *spare, bool erased)
{
    for (unsigned i = 0; i < 4096; i++) {
        g_assert_cmphex(data[i], ==, erased ? 0xff : 0);
    }
    for (unsigned i = 0; i < 12; i++) {
        g_assert_cmphex(spare[i], ==, erased ? 0xff :
                        ((i == 8 || i == 10) ? 0xff : 0));
    }
}

static void blank_read_modes(bool physical, bool packed)
{
    char *overlay, *saved_nand = nand_path;
    g_autofree char *image = NULL;
    g_autofree char *chip = g_build_filename(nand_path, "cs0", NULL);
    g_autofree char *base_page = g_build_filename(chip, "0.page", NULL);
    g_autofree char *short_page = g_build_filename(chip, "2.page", NULL);
    uint8_t data[4096], spare[12], record[4160];
    memset(record, 0x5a, sizeof(record));
    if (packed) {
        int fd = g_file_open_tmp("fmss-packed-XXXXXX", &image, NULL);
        g_assert_cmpint(fd, >=, 0); close(fd);
        /* Index0=data, index1=hole, index2=invalid. Index3 is out of range.
         * Invalid cases retain fallback bytes; this does not certify their
         * current permissive error policy as correct physical behavior. */
        uint8_t bytes[24 + 3 * 4 + sizeof(record)] = { 0 };
        static const uint32_t words[] = { 4096, 64, 1, 3, 1, 0, 2 };
        memcpy(bytes, "ITNAND01", 8);
        for (unsigned i = 0; i < G_N_ELEMENTS(words); i++) {
            uint32_t little = GUINT32_TO_LE(words[i]);
            memcpy(bytes + 8 + 4 * i, &little, sizeof(little));
        }
        memcpy(bytes + 24 + 3 * 4, record, sizeof(record));
        g_assert_true(g_file_set_contents(image, (char *)bytes, sizeof(bytes), NULL));
        nand_path = image;
    } else {
        g_assert_cmpint(g_mkdir_with_parents(chip, 0755), ==, 0);
        g_assert_true(g_file_set_contents(base_page, (char *)record, sizeof(record), NULL));
        /* Short files deliberately keep the old zero-padding policy. */
        g_assert_true(g_file_set_contents(short_page, (char *)record, 20, NULL));
    }
    if (physical) {
        g_setenv("FMSS_PHYSICAL", "1", true);
    } else {
        g_unsetenv("FMSS_PHYSICAL");
    }
    g_setenv("FMSS_ERASE", "1", true);
    QTestState *qts = start_board(&overlay);
    read_page(qts, 0, 0, data, spare);
    g_assert_cmpmem(data, sizeof(data), record, sizeof(data));
    g_assert_cmpmem(spare, sizeof(spare), record + 4096, sizeof(spare));
    read_page(qts, 0, 1, data, spare);
    assert_blank(data, spare, physical);
    if (packed) {
        read_page(qts, 0, 2, data, spare);
        assert_blank(data, spare, false);
        read_page(qts, 0, 3, data, spare);
        assert_blank(data, spare, false);
        read_page(qts, 1, 0, data, spare);
        assert_blank(data, spare, false);
    } else {
        read_page(qts, 0, 2, data, spare);
        for (unsigned i = 0; i < sizeof(data); i++) {
            g_assert_cmphex(data[i], ==, i < 20 ? 0x5a : 0);
        }
        for (unsigned i = 0; i < sizeof(spare); i++) {
            g_assert_cmphex(spare[i], ==, 0);
        }
    }
    /* A durable erased marker shadows a non-erased base record on either
     * backend. Programmed-page replay is exercised by the snapshot test. */
    g_autofree char *overlay_chip = g_build_filename(overlay, "cs0", NULL);
    g_autofree char *marker = g_build_filename(overlay_chip, "blk0.erased", NULL);
    g_assert_cmpint(g_mkdir_with_parents(overlay_chip, 0755), ==, 0);
    g_assert_true(g_file_set_contents(marker, "", 0, NULL));
    read_page(qts, 0, 0, data, spare);
    assert_blank(data, spare, physical);
    qtest_quit(qts);
    unlink(marker);rmdir(overlay_chip);rmdir(overlay);g_free(overlay);
    nand_path = saved_nand;
    if (packed) {
        unlink(image);
    } else {
        unlink(base_page);unlink(short_page);rmdir(chip);
    }
    g_setenv("FMSS_PHYSICAL", "1", true);
    g_unsetenv("FMSS_ERASE");
}


static void nonabsence_open_fallback(void)
{
    char *overlay, *saved_nand = nand_path;
    g_autofree char *badbase = NULL;
    int fd = g_file_open_tmp("fmss-not-directory-XXXXXX", &badbase, NULL);
    uint8_t data[4096], spare[12], record[4160];
    g_assert_cmpint(fd, >=, 0); close(fd);
    g_assert_true(g_file_set_contents(badbase, "x", 1, NULL));
    g_setenv("FMSS_PHYSICAL", "1", true);
    g_setenv("FMSS_ERASE", "1", true);
    nand_path = badbase;
    QTestState *qts = start_board(&overlay);
    /* Actual ENOTDIR base open, not a physical missing page. Preserve old
     * permissive fallback bytes without certifying that error policy. */
    read_page(qts, 0, 129, data, spare);
    assert_blank(data, spare, false);
    qtest_quit(qts);rmdir(overlay);g_free(overlay);
    nand_path = saved_nand;unlink(badbase);

    qts = start_board(&overlay);
    g_autofree char *chip = g_build_filename(overlay, "cs0", NULL);
    g_autofree char *page = g_build_filename(chip, "129.page", NULL);
    memset(record, 0x79, sizeof(record));
    g_assert_cmpint(g_mkdir_with_parents(chip, 0755), ==, 0);
    g_assert_true(g_file_set_contents(page, (char *)record, sizeof(record), NULL));
    /* First read indexes the actual overlay. A subsequent path failure must
     * not become FF merely because the base page is legitimately absent. */
    read_page(qts, 0, 129, data, spare);
    g_assert_cmpmem(data, sizeof(data), record, sizeof(data));
    g_assert_cmpint(unlink(page), ==, 0);g_assert_cmpint(rmdir(chip), ==, 0);
    g_assert_true(g_file_set_contents(chip, "x", 1, NULL));
    read_page(qts, 0, 129, data, spare);
    assert_blank(data, spare, false);
    qtest_quit(qts);unlink(chip);rmdir(overlay);g_free(overlay);
    g_unsetenv("FMSS_ERASE");
}

static void directory_physical(void) { blank_read_modes(true, false); }
static void directory_generated(void) { blank_read_modes(false, false); }
static void packed_physical(void) { blank_read_modes(true, true); }
static void packed_generated(void) { blank_read_modes(false, true); }

static void programmed_snapshot(bool physical)
{
    char *overlay;
    g_autofree char *state = NULL;
    uint8_t data[4096], spare[12] = { 0 }, back[4096], back_spare[12];
    uint8_t pristine[4096], pristine_spare[12];
    uint8_t erased[4096], erased_spare[12];
    g_autofree char *base_chip = g_build_filename(nand_path, "cs0", NULL);
    g_autofree char *base_page = g_build_filename(base_chip, "6.page", NULL);
    if (physical) {
        /* A real base page distinguishes an erased cache hit from a disk
         * fallback. Explicit physical erased pages must expose erased bytes. */
        uint8_t record[4160];
        memset(record, 0xa3, sizeof(record));
        g_assert_cmpint(g_mkdir_with_parents(base_chip, 0755), ==, 0);
        g_assert_true(g_file_set_contents(base_page, (char *)record, sizeof(record), NULL));
        g_setenv("FMSS_PHYSICAL", "1", true);
        g_setenv("FMSS_ERASE", "1", true);
    } else {
        g_unsetenv("FMSS_PHYSICAL");
        g_unsetenv("FMSS_ERASE");
    }
    QTestState *qts = start_board(&overlay);
    read_page(qts, 0, 5, pristine, pristine_spare);
    /* Logical zero is bookkeeping and has no generated disk destination.
     * The generated-mode page therefore exists ONLY in phys_pages. */
    memset(data, 0x5a, sizeof(data));
    spare[8] = 0x79;
    program(qts, 0, 5, data, spare);
    data[0] = 0xc3;
    spare[8] = 0x80;
    program(qts, 3, 129, data, spare);
    read_page(qts, 3, 129, back, back_spare);
    g_assert_cmpmem(back, sizeof(back), data, sizeof(data));
    g_assert_cmpmem(back_spare, sizeof(back_spare), spare, sizeof(spare));
    if (physical) {
        read_page(qts, 0, 6, erased, erased_spare);
        assert_blank(erased, erased_spare, true);
    }
    qtest_writel(qts, FMSS + 0xd28, 2);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd28), ==, 2);
    qtest_writel(qts, FMSS + 0xd38, 0x8000000c);
    qtest_writel(qts, FMSS + 0xd34, 0x80000016);
    qtest_writel(qts, FMSS + 0xd48, 0x30012000);
    qtest_writel(qts, FMSS + 0xd4c, 0x20011000);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd38), ==, 0x8000000c);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd34), ==, 0x80000016);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd48), ==, 0x30012000);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd4c), ==, 0x20011000);
    g_assert_true(migrate(qts, &state));
    qtest_quit(qts);
    if (physical) {
        /* Prove the serialized erase map (including direct key zero), rather
         * than reconstructing it from its backing marker file. This is an
         * isolated firmware-free fixture, not a valid user snapshot edit. */
        g_autofree char *marker = g_build_filename(overlay, "cs0", "blk0.erased", NULL);
        g_assert_cmpint(unlink(marker), ==, 0);
    }

    qts = qtest_initf("-machine iPod-Touch,bootrom=%s,nor=%s,nand=%s,nandrw=%s "
                      "-display none -audio driver=none -nic none -incoming defer",
                      rom_path, nor_path, nand_path, overlay);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    qtest_qmp_assert_success(qts, "{ 'execute': 'migrate-incoming', "
                                "'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(qts, "RESUME");
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd28), ==, 2);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd38), ==, 0x8000000c);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd34), ==, 0x80000016);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd48), ==, 0x30012000);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd4c), ==, 0x20011000);
    if (physical) {
        read_page(qts, 0, 6, back, back_spare);
        assert_blank(back, back_spare, true);
        g_assert_cmpmem(back, sizeof(back), erased, sizeof(erased));
        g_assert_cmpmem(back_spare, sizeof(back_spare), erased_spare, sizeof(erased_spare));
    }
    read_page(qts, 3, 129, back, back_spare);
    g_assert_cmpmem(back, sizeof(back), data, sizeof(data));
    g_assert_cmpmem(back_spare, sizeof(back_spare), spare, sizeof(spare));
    data[0] = 0x5a;
    spare[8] = 0x79;
    read_page(qts, 0, 5, back, back_spare);
    g_assert_cmpmem(back, sizeof(back), data, sizeof(data));
    g_assert_cmpmem(back_spare, sizeof(back_spare), spare, sizeof(spare));
    qtest_qmp_assert_success(qts, "{ 'execute': 'system_reset' }");
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd28), ==, 0);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd38), ==, 0);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd34), ==, 0);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd48), ==, 0);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xd4c), ==, 0);
    read_page(qts, 0, 5, back, back_spare);
    if (physical) {
        g_assert_cmpmem(back, sizeof(back), data, sizeof(data));
    } else {
        /* A cold boot rebuilds the generated FTL; its temporary mapping must
         * not shadow the new physical view. */
        g_assert_cmpmem(back, sizeof(back), pristine, sizeof(pristine));
        g_assert_cmpmem(back_spare, sizeof(back_spare), pristine_spare, sizeof(pristine_spare));
    }
    qtest_quit(qts);
    unlink(state);
    if (physical) {
        unlink(base_page);
        rmdir(base_chip);
    }
    for (unsigned cs = 0; cs < 4; cs++) {
        g_autofree char *chip = g_strdup_printf("%s/cs%u", overlay, cs);
        GDir *dir = g_dir_open(chip, 0, NULL);
        if (dir) {
            const char *name;
            while ((name = g_dir_read_name(dir))) {
                g_autofree char *path = g_build_filename(chip, name, NULL);
                unlink(path);
            }
            g_dir_close(dir);
        }
        rmdir(chip);
    }
    rmdir(overlay);
    g_free(overlay);
    g_setenv("FMSS_PHYSICAL", "1", true);
    g_unsetenv("FMSS_ERASE");
}

static void physical_snapshot(void)
{
    programmed_snapshot(true);
}

static void generated_snapshot(void)
{
    programmed_snapshot(false);
}

/* Sequencer transactions use QEMU physical memory results and LE wire words. */
static QTestState *start_transaction_board(char **overlay, char **log)
{
    *overlay = g_dir_make_tmp("fmss-transactions-XXXXXX", NULL);
    *log = g_build_filename(*overlay, "transactions.log", NULL);
    return qtest_initf("-machine iPod-Touch,bootrom=%s,nor=%s,nand=%s,nandrw=%s "
                       "-display none -audio driver=none -nic none "
                       "-d guest_errors -D %s", rom_path, nor_path, nand_path,
                       *overlay, *log);
}

#define CPU_DMA_UNMAPPED 0xf0000000ULL
#define CPU_DMA_RAM_END (0x0ff00000ULL + 0x00100000ULL)

static void cpu_write_source_guard(void)
{
    char *overlay, *log;
    QTestState *qts = start_transaction_board(&overlay, &log);
    qtest_writel(qts, RAM, 1);
    qtest_writel(qts, RAM + 4, 39);
    qtest_writel(qts, RAM + 8, 0);
    qtest_writel(qts, RAM + 0x1000, CPU_DMA_UNMAPPED);
    qtest_writel(qts, RAM + 0x1004, RAM + 0x10800);
    qtest_writel(qts, FMSS + 0xd10, RAM);
    qtest_writel(qts, FMSS + 0xd20, RAM + 0x1000);
    qtest_writel(qts, FMSS + 0xd1c, RAM + 0x2000);
    qtest_writel(qts, FMSS + 0xd30, 0xa02);
    qtest_writel(qts, FMSS + 0xd38, 1);
    QDict *reply = qtest_qmp(qts, "{ 'execute': 'query-status' }");
    QDict *status = qdict_get_qdict(reply, "return");
    g_assert_cmpstr(qdict_get_str(status, "status"), ==, "io-error");
    qobject_unref(reply);
    qtest_quit(qts);
    g_autofree char *page = g_build_filename(overlay, "cs0", "39.page", NULL);
    g_assert_false(g_file_test(page, G_FILE_TEST_EXISTS));
    /* Existing error_report diagnostic goes to stderr, not the -D log. */
    /* This is the existing RAM-only source/fatal policy, not a new IRQ claim. */
    unlink(log); rmdir(overlay); g_free(log); g_free(overlay);
}
/* The stock kernel's block erase as the sequencer issues it (FMCTRL0 chip enable, 0x60, row in FMADDR0, 0xD0), and
 * the clean status the driver takes for a blank page, on a physical image. */
static uint32_t run_status(QTestState *qts)
{
    /* The driver reads CSSTATUS after the program it started, the one the transfer completed with. */
    return qtest_readl(qts, FMSS + 0xc30);
}

static void erase_block_and_clean_status(void)
{
    char *overlay;
    uint8_t pattern[4096], meta[12], data[4096], spare[12];
    memset(pattern, 0x3c, sizeof(pattern));
    memset(meta, 0x11, sizeof(meta));
    QTestState *qts = start_board(&overlay);

    read_page(qts, 0, 130, data, spare);
    assert_blank(data, spare, true);
    g_assert_cmphex(run_status(qts), ==, 1u << 29);

    program(qts, 0, 130, pattern, meta);
    program(qts, 0, 131, pattern, meta);
    program(qts, 1, 130, pattern, meta);
    program(qts, 0, 300, pattern, meta);
    read_page(qts, 0, 130, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    g_assert_cmphex(run_status(qts), ==, 1);

    static const uint32_t erase[] = {
        0x01000000, 1u << 1,     /* FMCTRL0: chip enable 0 */
        0x01000008, 0x60,
        0x0100000c, 130,         /* any page of block 1 */
        0x01000008, 0xd0,
        0, 0
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(erase); i++) {
        qtest_writel(qts, RAM + 0x4000 + 4 * i, erase[i]);
    }
    /* A clean read's status belongs to its own program run: the erase run after it reports plain completion. */
    read_page(qts, 0, 1000, data, spare);
    g_assert_cmphex(run_status(qts), ==, 1u << 29);
    qtest_writel(qts, FMSS + 0xc04, RAM + 0x4000);
    qtest_writel(qts, FMSS + 0xc00, 0xffb5);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xc30), ==, 1);
    qtest_writel(qts, FMSS + 0xc00, 8);

    for (unsigned page = 130; page <= 131; page++) {
        read_page(qts, 0, page, data, spare);
        assert_blank(data, spare, true);
        g_assert_cmphex(run_status(qts), ==, 1u << 29);
    }
    /* Other chips and blocks keep their pages. */
    read_page(qts, 1, 130, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    read_page(qts, 0, 300, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    g_assert_cmphex(run_status(qts), ==, 1);
    /* Programming the erased block works again, and the erase is durable. */
    program(qts, 0, 131, pattern, meta);
    read_page(qts, 0, 131, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    qtest_quit(qts);

    g_autofree char *marker = g_build_filename(overlay, "cs0", "blk1.erased", NULL);
    g_assert_true(g_file_test(marker, G_FILE_TEST_EXISTS));
    qts = start_board_with(overlay);
    read_page(qts, 0, 130, data, spare);
    assert_blank(data, spare, true);
    read_page(qts, 0, 131, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    qtest_quit(qts);
    g_autofree char *cmd = g_strdup_printf("rm -rf '%s'", overlay);
    g_assert_cmpint(system(cmd), ==, 0);
    g_free(overlay);
}

/* A NAND image store (hw/arm/nand-image.c): geometry.json and cs<N>.pages, written in place, no nandrw. */
static char *image_store(const char *blank)
{
    char *dir = g_dir_make_tmp("fmss-image-XXXXXX", NULL);
    g_autofree char *geometry = g_build_filename(dir, "geometry.json", NULL);
    g_autofree char *json = g_strdup_printf(
        "{\"storage_format\": \"nand-xor-blank-v2\", \"blank\": \"%s\", \"chip_selects\": 4, "
        "\"page_bytes\": 4096, \"spare_bytes\": 64, \"pages_per_block\": 128, \"blocks_per_ce\": 4096}", blank);
    g_assert_true(g_file_set_contents(geometry, json, -1, NULL));
    return dir;
}

static QTestState *start_image(const char *dir)
{
    return qtest_initf("-machine iPod-Touch,bootrom=%s,nor=%s,nand=%s "
                       "-display none -audio driver=none -nic none -d unimp",
                       rom_path, nor_path, dir);
}

static void remove_image(char *dir)
{
    for (unsigned cs = 0; cs < 4; cs++) {
        g_autofree char *chip = g_strdup_printf("%s/cs%u.pages", dir, cs);
        unlink(chip);
    }
    g_autofree char *geometry = g_build_filename(dir, "geometry.json", NULL);
    unlink(geometry);
    g_assert_cmpint(rmdir(dir), ==, 0);
    g_free(dir);
}

/* Physical mode (main's default): a hole reads as the store's blank, a program lands in the chip file (stored XOR
 * blank), an erase makes its block blank again, and all of it is there after the emulator is started again. */
static void image_store_program_erase_reopen(void)
{
    char *dir = image_store("ff");
    uint8_t pattern[4096], meta[12], data[4096], spare[12], stored[4160];
    memset(pattern, 0x3c, sizeof(pattern));
    memset(meta, 0x11, sizeof(meta));
    QTestState *qts = start_image(dir);

    read_page(qts, 1, 7, data, spare);
    assert_blank(data, spare, true);
    program(qts, 1, 7, pattern, meta);
    program(qts, 0, 130, pattern, meta);
    program(qts, 0, 300, pattern, meta);
    read_page(qts, 1, 7, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    g_assert_cmpmem(spare, sizeof(spare), meta, sizeof(meta));

    static const uint32_t erase[] = {
        0x01000000, 1u << 1,     /* FMCTRL0: chip enable 0 */
        0x01000008, 0x60,
        0x0100000c, 131,         /* any page of block 1 */
        0x01000008, 0xd0,
        0, 0
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(erase); i++) {
        qtest_writel(qts, RAM + 0x4000 + 4 * i, erase[i]);
    }
    qtest_writel(qts, FMSS + 0xc04, RAM + 0x4000);
    qtest_writel(qts, FMSS + 0xc00, 0xffb5);
    g_assert_cmphex(qtest_readl(qts, FMSS + 0xc30), ==, 1);
    qtest_writel(qts, FMSS + 0xc00, 8);
    read_page(qts, 0, 130, data, spare);
    assert_blank(data, spare, true);
    qtest_quit(qts);

    /* On disk: the record XOR the blank, at record * 4160. */
    g_autofree char *chip = g_build_filename(dir, "cs1.pages", NULL);
    int fd = open(chip, O_RDONLY);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(pread(fd, stored, sizeof(stored), 7 * 4160), ==, sizeof(stored));
    close(fd);
    g_assert_cmphex(stored[0], ==, 0x3c ^ 0xff);
    g_assert_cmphex(stored[4096], ==, 0x11 ^ 0xff);
    g_assert_cmphex(stored[4096 + 12], ==, 0xff);  /* past the driver's 12 bytes: the model's zero padding */

    qts = start_image(dir);
    read_page(qts, 1, 7, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    g_assert_cmpmem(spare, sizeof(spare), meta, sizeof(meta));
    read_page(qts, 0, 300, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    read_page(qts, 0, 130, data, spare);
    assert_blank(data, spare, true);
    qtest_quit(qts);
    remove_image(dir);
}

/* The generated layout's blank (FirmwareKit's n72 stores): a hole reads as fmss_blank_page's generated page, and a
 * write lands at the logical home, as the page files' overlay did. */
static void image_store_generated(void)
{
    char *dir = image_store("n72-generated");
    uint8_t pattern[4096], meta[12] = { 0 }, data[4096], spare[12];
    struct stat st;
    g_unsetenv("FMSS_PHYSICAL");
    QTestState *qts = start_image(dir);
    read_page(qts, 2, 256, data, spare);
    assert_blank(data, spare, false);
    /* logical 3 (block 0) lives at cs3 page 256 under the layout formula */
    memset(pattern, 0x6b, sizeof(pattern));
    meta[0] = 3;
    program(qts, 0, 5000, pattern, meta);
    qtest_quit(qts);
    g_autofree char *chip = g_build_filename(dir, "cs3.pages", NULL);
    g_assert_cmpint(stat(chip, &st), ==, 0);
    g_assert_cmpint(st.st_size, ==, 4096LL * 128 * 4160);
    qts = start_image(dir);
    read_page(qts, 3, 256, data, spare);
    g_assert_cmpmem(data, sizeof(data), pattern, sizeof(pattern));
    for (unsigned i = 0; i < sizeof(spare); i++) {  /* stored with the generated layout's own spare */
        g_assert_cmphex(spare[i], ==, (i == 8 || i == 10) ? 0xff : 0);
    }
    qtest_quit(qts);
    g_setenv("FMSS_PHYSICAL", "1", true);
    remove_image(dir);
}

static void image_store_refuses_overlay(void)
{
    char *dir = image_store("ff");
    g_autofree char *overlay = g_dir_make_tmp("fmss-overlay-XXXXXX", NULL);
    g_autofree char *machine = g_strdup_printf("iPod-Touch,bootrom=%s,nor=%s,nand=%s,nandrw=%s",
                                               rom_path, nor_path, dir, overlay);
    char *argv[] = { getenv("QTEST_QEMU_BINARY"), "-machine", machine, "-display", "none", "-audio", "driver=none",
                     "-nic", "none", "-monitor", "none", "-serial", "none", "-S", NULL };
    expect_startup_failure(argv, "takes no nandrw overlay");
    rmdir(overlay);
    remove_image(dir);
}

int main(int argc, char **argv)
{
    g_autofree char *rom = g_malloc0(131072);
    g_autofree char *nor = g_malloc0(1048576);
    int fd, result;
    g_setenv("FMSS_PHYSICAL", "1", true);
    fd = g_file_open_tmp("fmss-rom-XXXXXX", &rom_path, NULL);
    g_assert_cmpint(fd, >=, 0); close(fd);
    fd = g_file_open_tmp("fmss-nor-XXXXXX", &nor_path, NULL);
    g_assert_cmpint(fd, >=, 0); close(fd);
    g_assert_true(g_file_set_contents(rom_path, rom, 131072, NULL));
    g_assert_true(g_file_set_contents(nor_path, nor, 1048576, NULL));
    nand_path = g_dir_make_tmp("fmss-base-XXXXXX", NULL);
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/ipod/fmss/mode-mismatch", snapshot_mode_mismatch);
    qtest_add_func("/ipod/fmss/physical-snapshot", physical_snapshot);
    qtest_add_func("/ipod/fmss/generated-snapshot", generated_snapshot);
    qtest_add_func("/ipod/fmss/erase-block-clean-status", erase_block_and_clean_status);
    qtest_add_func("/ipod/fmss/nonabsence-open-fallback", nonabsence_open_fallback);
    qtest_add_func("/ipod/fmss/directory-physical-erased", directory_physical);
    qtest_add_func("/ipod/fmss/directory-generated-blank", directory_generated);
    qtest_add_func("/ipod/fmss/packed-physical-erased", packed_physical);
    qtest_add_func("/ipod/fmss/packed-generated-blank", packed_generated);
    qtest_add_func("/ipod/fmss/cpu-write-source-guard", cpu_write_source_guard);
    qtest_add_func("/ipod/fmss/image-store", image_store_program_erase_reopen);
    qtest_add_func("/ipod/fmss/image-store-generated", image_store_generated);
    qtest_add_func("/ipod/fmss/image-store-refuses-overlay", image_store_refuses_overlay);
    result = g_test_run();
    unlink(rom_path); unlink(nor_path); rmdir(nand_path);
    g_free(rom_path); g_free(nor_path); g_free(nand_path);
    return result;
}
