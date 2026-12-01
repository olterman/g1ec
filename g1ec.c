// SPDX-License-Identifier: MIT
/*
 * g1ec - fan / RGB control for the TECNO MEGA MINI GAMING G1 (Linux)
 *
 * The EC protocol, register map and fan curves are ported from
 * https://github.com/vlinkevych/megamini-g1-toolkit (MIT licensed).
 *
 * That project's "driver/" directory only contains inpoutx64.dll, a Windows
 * kernel driver, which is not portable. The useful, portable part is the
 * ITE embedded-controller protocol: a 0x80/0x81 indexed-register command
 * interface on the vendor's EC2 port pair (command 0x6C, data 0x68).
 *
 * This program talks to it from userspace through ioperm()/inb()/outb()
 * (falling back to /dev/port). It is intentionally a single file with no
 * dependencies. See README.md before writing anything to the EC.
 *
 * Register map (confirmed on board G01RA by the Windows toolkit):
 *   0x2C  RGB backlight on/off
 *   0x72  CPU sensor temp (C)
 *   0x73  board/ambient temp (C)
 *   0x76  charger sensor temp (C)
 *   0x77  power-delivery sensor temp (C)
 *   0x78  battery temp (C)
 *   0x79  CPU DTS temp (C)
 *   0x9A/0x9B  fan 1 (intake)  RPM, high/low
 *   0x9C/0x9D  fan 2 (radiator) RPM, high/low
 *   0xA0/0xA1  fan 1 debug mode / duty %
 *   0xA2/0xA3  fan 2 debug mode / duty %
 *   0xBB/0xBC  fan 1 target RPM, high/low
 *   0xBD/0xBE  fan 2 target RPM, high/low
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/io.h>
#include <time.h>
#include <unistd.h>

#define EC_STATUS_OBF 0x01 /* output buffer full: data ready to read */
#define EC_STATUS_IBF 0x02 /* input buffer full: EC busy with last byte */
#define EC_CMD_READ 0x80
#define EC_CMD_WRITE 0x81

#define POLL_TIMEOUT_MS 500
#define POLL_SLEEP_US 50

/* Registers */
#define REG_RGB 0x2C
#define REG_CPU_TEMP 0x72
#define REG_BOARD_TEMP 0x73
#define REG_CHARGER_TEMP 0x76
#define REG_PD_TEMP 0x77
#define REG_BATTERY_TEMP 0x78
#define REG_DTS_TEMP 0x79
#define REG_FAN1_RPM_H 0x9A
#define REG_FAN1_RPM_L 0x9B
#define REG_FAN2_RPM_H 0x9C
#define REG_FAN2_RPM_L 0x9D
#define REG_FAN1_MODE 0xA0
#define REG_FAN1_DUTY 0xA1
#define REG_FAN2_MODE 0xA2
#define REG_FAN2_DUTY 0xA3

static unsigned short ec_cmd = 0x6C;
static unsigned short ec_data = 0x68;
static int ec_ioperm;
static int ec_fd = -1;

/* ---------------------------------------------------------------- port I/O */

static int port_in(unsigned short port, uint8_t *value)
{
    if (ec_ioperm) {
        *value = inb(port);
        return 0;
    }
    if (pread(ec_fd, value, 1, (off_t)port) != 1)
        return -1;
    return 0;
}

static int port_out(unsigned short port, uint8_t value)
{
    if (ec_ioperm) {
        outb(value, port);
        return 0;
    }
    if (pwrite(ec_fd, &value, 1, (off_t)port) != 1)
        return -1;
    return 0;
}

static int ec_open(unsigned short cmd, unsigned short data)
{
    unsigned short base = cmd < data ? cmd : data;
    unsigned short top = cmd < data ? data : cmd;
    unsigned int len = top - base + 1;

    ec_cmd = cmd;
    ec_data = data;

    if (geteuid() != 0) {
        fprintf(stderr,
                "g1ec: must run as root (raw I/O port access needs CAP_SYS_RAWIO)\n");
        return -1;
    }

    if (ioperm(base, len, 1) == 0) {
        ec_ioperm = 1;
        return 0;
    }

    /* Some hardened/container setups block ioperm but still allow /dev/port. */
    ec_fd = open("/dev/port", O_RDWR | O_CLOEXEC);
    if (ec_fd < 0) {
        fprintf(stderr, "g1ec: ioperm(%#x..%#x) failed: %s; /dev/port: %s\n",
                base, top, strerror(errno), strerror(errno));
        return -1;
    }
    ec_ioperm = 0;
    return 0;
}

static void ec_close(void)
{
    if (ec_fd >= 0) {
        close(ec_fd);
        ec_fd = -1;
    }
}

/* Wait for (status & mask) == want on the command port. */
static int ec_wait(uint8_t mask, uint8_t want)
{
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;) {
        uint8_t status;
        if (port_in(ec_cmd, &status) < 0)
            return -1;
        if ((status & mask) == want)
            return 0;

        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                          (now.tv_nsec - start.tv_nsec) / 1000000L;
        if (elapsed_ms >= POLL_TIMEOUT_MS)
            return -1;
        usleep(POLL_SLEEP_US);
    }
}

/* Standard ACPI EC indexed read: command, address, wait OBF, read data. */
static int ec_read(uint8_t reg, uint8_t *value)
{
    if (ec_wait(EC_STATUS_IBF, 0) < 0)
        return -1;
    if (port_out(ec_cmd, EC_CMD_READ) < 0)
        return -1;
    if (ec_wait(EC_STATUS_IBF, 0) < 0)
        return -1;
    if (port_out(ec_data, reg) < 0)
        return -1;
    if (ec_wait(EC_STATUS_OBF, EC_STATUS_OBF) < 0)
        return -1;
    return port_in(ec_data, value);
}

static int ec_write(uint8_t reg, uint8_t value)
{
    if (ec_wait(EC_STATUS_IBF, 0) < 0)
        return -1;
    if (port_out(ec_cmd, EC_CMD_WRITE) < 0)
        return -1;
    if (ec_wait(EC_STATUS_IBF, 0) < 0)
        return -1;
    if (port_out(ec_data, reg) < 0)
        return -1;
    if (ec_wait(EC_STATUS_IBF, 0) < 0)
        return -1;
    return port_out(ec_data, value);
}

/* ----------------------------------------------------------------- sensors */

static int read_u8(uint8_t reg, int *out)
{
    uint8_t v;
    if (ec_read(reg, &v) < 0)
        return -1;
    *out = v;
    return 0;
}

static int read_rpm(uint8_t reg_h, uint8_t reg_l, int *out)
{
    int hi, lo;
    if (read_u8(reg_h, &hi) < 0 || read_u8(reg_l, &lo) < 0)
        return -1;
    *out = (hi << 8) | lo;
    return 0;
}

static int plausible_temp(int t) { return t >= 0 && t <= 120; }
static int plausible_rpm(int r) { return r >= 0 && r <= 12000; }

/*
 * Score how much the selected port pair looks like this board's EC.
 * Read-only; safe to call before any write.
 */
static int ec_detect(void)
{
    int score = 0, v;
    uint8_t status;

    if (port_in(ec_cmd, &status) < 0)
        return -1;
    if (status == 0xFF) /* floating bus, no device */
        return 0;

    if (read_u8(REG_CPU_TEMP, &v) == 0 && plausible_temp(v))
        score += 2;
    if (read_u8(REG_BOARD_TEMP, &v) == 0 && plausible_temp(v))
        score += 2;
    if (read_rpm(REG_FAN1_RPM_H, REG_FAN1_RPM_L, &v) == 0 && plausible_rpm(v))
        score += 3;
    if (read_rpm(REG_FAN2_RPM_H, REG_FAN2_RPM_L, &v) == 0 && plausible_rpm(v))
        score += 3;
    if (read_u8(REG_RGB, &v) == 0 && v <= 1)
        score += 1;

    return score;
}

static int require_ec(int force)
{
    int score = ec_detect();

    if (score < 0) {
        fprintf(stderr, "g1ec: EC did not respond on cmd=%#x data=%#x\n",
                ec_cmd, ec_data);
        return -1;
    }
    if (score < 4 && !force) {
        fprintf(stderr,
                "g1ec: refusing to write: EC at cmd=%#x data=%#x does not look "
                "like this board's controller (score %d/11).\n"
                "      Run 'g1ec probe' first, or pass --force if you are sure.\n",
                ec_cmd, ec_data, score);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------- usage */

static void usage(FILE *f)
{
    fprintf(f,
        "g1ec - fan and RGB control for the TECNO MEGA MINI GAMING G1\n"
        "\n"
        "Usage: g1ec [options] <command> [args]\n"
        "\n"
        "Read-only:\n"
        "  probe [--dump]         identify the EC and print its registers\n"
        "  status                 temperatures, fan RPM, fan mode, RGB state\n"
        "  watch [SEC] [MS] [FROM] [TO]   report EC registers that change\n"
        "  trace REG[,REG...] [SEC] [MS]  print values whenever they change\n"
        "\n"
        "Control (root, writes EC):\n"
        "  fan <1|2> <0-100>      set fan duty; 1 = intake, 2 = radiator\n"
        "  fan <1|2> auto         return a fan to the board's own curve\n"
        "  boost                  both fans to 100%%\n"
        "  rgb <on|off|toggle>    RGB backlight\n"
        "  restore                both fans back to the board's own curve\n"
        "  smart [--interval N]   run the temperature curve in the foreground\n"
        "\n"
        "Options:\n"
        "  --pair ec2|legacy      EC2 ports 0x6C/0x68 (default) or ACPI 0x66/0x62\n"
        "  --cmd HEX --data HEX   override ports explicitly\n"
        "  --force                write even if probe does not recognize the EC\n"
        "  -h, --help\n"
        "\n"
        "The legacy pair is normally owned by the kernel ACPI EC driver; using\n"
        "it directly is a last resort. See README.md.\n");
}

/* --------------------------------------------------------------- commands */

static const struct {
    uint8_t reg;
    const char *name;
} known_regs[] = {
    { REG_RGB, "RGB backlight" },
    { REG_CPU_TEMP, "CPU temp C" },
    { REG_BOARD_TEMP, "board temp C" },
    { REG_CHARGER_TEMP, "charger temp C" },
    { REG_PD_TEMP, "PD temp C" },
    { REG_BATTERY_TEMP, "battery temp C" },
    { REG_DTS_TEMP, "CPU DTS temp C" },
    { REG_FAN1_RPM_H, "fan1 RPM high" },
    { REG_FAN1_RPM_L, "fan1 RPM low" },
    { REG_FAN2_RPM_H, "fan2 RPM high" },
    { REG_FAN2_RPM_L, "fan2 RPM low" },
    { REG_FAN1_MODE, "fan1 debug mode" },
    { REG_FAN1_DUTY, "fan1 duty %" },
    { REG_FAN2_MODE, "fan2 debug mode" },
    { REG_FAN2_DUTY, "fan2 duty %" },
    { 0xBB, "fan1 target RPM high" },
    { 0xBC, "fan1 target RPM low" },
    { 0xBD, "fan2 target RPM high" },
    { 0xBE, "fan2 target RPM low" },
};

static const char *known_name(uint8_t reg)
{
    for (size_t i = 0; i < sizeof(known_regs) / sizeof(known_regs[0]); i++)
        if (known_regs[i].reg == reg)
            return known_regs[i].name;
    return "";
}

static int cmd_status(void)
{
    int cpu = 0, board = 0, pd = 0, dts = 0;
    int rpm1 = 0, rpm2 = 0, rgb = 0, mode1 = 0, duty1 = 0, mode2 = 0, duty2 = 0;
    int ok = 1;

    ok &= read_u8(REG_CPU_TEMP, &cpu) == 0;
    ok &= read_u8(REG_BOARD_TEMP, &board) == 0;
    ok &= read_u8(REG_PD_TEMP, &pd) == 0;
    ok &= read_u8(REG_DTS_TEMP, &dts) == 0;
    ok &= read_rpm(REG_FAN1_RPM_H, REG_FAN1_RPM_L, &rpm1) == 0;
    ok &= read_rpm(REG_FAN2_RPM_H, REG_FAN2_RPM_L, &rpm2) == 0;
    ok &= read_u8(REG_RGB, &rgb) == 0;
    ok &= read_u8(REG_FAN1_MODE, &mode1) == 0;
    ok &= read_u8(REG_FAN1_DUTY, &duty1) == 0;
    ok &= read_u8(REG_FAN2_MODE, &mode2) == 0;
    ok &= read_u8(REG_FAN2_DUTY, &duty2) == 0;

    if (!ok) {
        fprintf(stderr, "g1ec: EC read failed; wrong port pair, or not root?\n");
        return 1;
    }

    char btmp[16], ptmp[16], dtmp[16];
    if (board > 0)
        snprintf(btmp, sizeof btmp, "%d C", board);
    else
        strcpy(btmp, "n/a");
    if (pd > 0)
        snprintf(ptmp, sizeof ptmp, "%d C", pd);
    else
        strcpy(ptmp, "n/a");
    if (dts > 0)
        snprintf(dtmp, sizeof dtmp, "%d C", dts);
    else
        strcpy(dtmp, "n/a");

    printf("CPU %d C   board %s   PD %s   DTS %s\n", cpu, btmp, ptmp, dtmp);
    printf("fan1 (intake)   %4d RPM   %s", rpm1, mode1 ? "manual" : "auto");
    if (mode1)
        printf(" at %d %%", duty1);
    putchar('\n');
    printf("fan2 (radiator) %4d RPM   %s", rpm2, mode2 ? "manual" : "auto");
    if (mode2)
        printf(" at %d %%", duty2);
    putchar('\n');
    printf("RGB backlight   %s\n", rgb ? "on" : "off");
    return 0;
}

static long elapsed_ms(const struct timespec *start, const struct timespec *now)
{
    return (now->tv_sec - start->tv_sec) * 1000L +
           (now->tv_nsec - start->tv_nsec) / 1000000L;
}

/*
 * Read-only sampler: read all 256 EC registers repeatedly and report which
 * ones change. This is how you look for hidden lighting/animation state that
 * the Windows vendor tool never exposes: run it while the RGB effect is
 * cycling and look for registers outside the known sensor/RPM block.
 */
static int cmd_watch(int seconds, int interval_ms, int from, int to)
{
    uint8_t last[256];
    int minv[256] = { 0 };
    int maxv[256] = { 0 };
    unsigned changes[256] = { 0 };
    int seen[256] = { 0 };
    struct timespec start, now;
    int score;

    if (seconds <= 0)
        seconds = 10;
    if (interval_ms < 0)
        interval_ms = 0;
    if (from < 0)
        from = 0;
    if (to > 255)
        to = 255;
    if (from > to) {
        fprintf(stderr, "g1ec: bad register range %#x..%#x\n", from, to);
        return 2;
    }

    score = ec_detect();
    if (score < 0) {
        fprintf(stderr, "g1ec: EC did not respond\n");
        return 1;
    }
    fprintf(stderr,
            "g1ec: sampling EC registers %#04x-%#04x for %d s (read-only), "
            "detection score %d/11\n", from, to, seconds, score);

    clock_gettime(CLOCK_MONOTONIC, &start);
    do {
        for (int r = from; r <= to; r++) {
            uint8_t v;

            if (ec_read((uint8_t)r, &v) < 0)
                continue;
            if (!seen[r]) {
                last[r] = v;
                minv[r] = maxv[r] = v;
                seen[r] = 1;
            } else if (v != last[r]) {
                changes[r]++;
                last[r] = v;
                if (v < minv[r])
                    minv[r] = v;
                if (v > maxv[r])
                    maxv[r] = v;
            }
        }
        if (interval_ms)
            usleep(interval_ms * 1000);
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (elapsed_ms(&start, &now) < (long)seconds * 1000);

    printf("reg   %-26s changes  min  max  last\n", "name");
    int any = 0;
    for (int r = from; r <= to; r++) {
        if (!changes[r])
            continue;
        printf("0x%02X  %-26s %7u  %3d  %3d  %3u\n", r,
               known_name((uint8_t)r), changes[r], minv[r], maxv[r],
               last[r]);
        any = 1;
    }
    if (!any)
        printf("(no register changed during the sample)\n");

    printf("\nKnown sensors and RPM registers change normally. Lighting state,\n"
           "if it is exposed at all, is most likely near 0x2C; look for\n"
           "registers outside 0x72-0x79, 0x9A-0x9D and 0xBB-0xBE.\n");
    return 0;
}

static int parse_reg_list(const char *s, int *regs, int max)
{
    int n = 0;
    const char *p = s;

    while (*p && n < max) {
        char *end;
        long v;

        while (*p == ',' || *p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;

        v = strtol(p, &end, 0);
        if (end == p || v < 0 || v > 255)
            return -1;
        regs[n++] = (int)v;
        p = end;
    }
    return n;
}

/*
 * Print the values of a few registers whenever any of them changes. This is
 * for identifying what 0x1E/0x1F/0x21 actually are: a smooth periodic trace
 * looks like an animation/RGB value, while irregular movement looks like pump
 * or power telemetry.
 */
static int cmd_trace(const char *list, int seconds, int interval_ms)
{
    int regs[32];
    int prev[32];
    int seen[32] = { 0 };
    int n = parse_reg_list(list, regs, 32);
    struct timespec start, now;

    if (n <= 0) {
        fprintf(stderr, "g1ec: trace needs REG[,REG...]\n");
        return 2;
    }
    if (seconds <= 0)
        seconds = 10;
    if (interval_ms < 0)
        interval_ms = 0;

    printf(" time");
    for (int i = 0; i < n; i++)
        printf("  0x%02X", regs[i]);
    putchar('\n');

    clock_gettime(CLOCK_MONOTONIC, &start);
    do {
        int vals[32];
        int changed = 0;

        for (int i = 0; i < n; i++) {
            uint8_t v;

            if (ec_read((uint8_t)regs[i], &v) < 0)
                vals[i] = -1;
            else
                vals[i] = v;
            if (!seen[i] || vals[i] != prev[i])
                changed = 1;
        }

        if (changed) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            printf("%6.2f", elapsed_ms(&start, &now) / 1000.0);
            for (int i = 0; i < n; i++) {
                if (vals[i] < 0)
                    printf("    ??");
                else
                    printf("  %4d", vals[i]);
                prev[i] = vals[i];
                seen[i] = 1;
            }
            putchar('\n');
            fflush(stdout);
        }

        if (interval_ms)
            usleep(interval_ms * 1000);
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (elapsed_ms(&start, &now) < (long)seconds * 1000);

    return 0;
}

static int cmd_probe(int dump)
{
    int score = ec_detect();

    if (score < 0) {
        fprintf(stderr, "g1ec: no response on cmd=%#x data=%#x\n",
                ec_cmd, ec_data);
        return 1;
    }

    printf("EC command port %#x, data port %#x\n", ec_cmd, ec_data);
    printf("Detection score %d/11 %s\n", score,
           score >= 4 ? "(looks like the G1 EC)" : "(does not look like the G1 EC)");

    if (dump) {
        printf("\n    00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F\n");
        for (int row = 0; row < 256; row += 16) {
            printf("%02X: ", row);
            for (int col = 0; col < 16; col++) {
                uint8_t rv;
                if (ec_read((uint8_t)(row + col), &rv) < 0)
                    printf("?? ");
                else
                    printf("%02X ", rv);
            }
            putchar('\n');
        }
        putchar('\n');
    }

    for (size_t i = 0; i < sizeof(known_regs) / sizeof(known_regs[0]); i++) {
        uint8_t rv;
        if (ec_read(known_regs[i].reg, &rv) == 0)
            printf("  %#04x  %-20s %d\n", known_regs[i].reg,
                   known_regs[i].name, rv);
        else
            printf("  %#04x  %-20s <read failed>\n", known_regs[i].reg,
                   known_regs[i].name);
    }

    int rpm1, rpm2, t;
    if (read_rpm(REG_FAN1_RPM_H, REG_FAN1_RPM_L, &rpm1) == 0 &&
        read_rpm(REG_FAN2_RPM_H, REG_FAN2_RPM_L, &rpm2) == 0)
        printf("\n  fan1 %d RPM, fan2 %d RPM\n", rpm1, rpm2);
    if (read_u8(REG_CPU_TEMP, &t) == 0)
        printf("  CPU sensor %d C\n", t);

    return score >= 4 ? 0 : 1;
}

static int cmd_fan(int fan, const char *arg, int force)
{
    int duty;
    uint8_t mode_reg, duty_reg;

    if (fan == 1) {
        mode_reg = REG_FAN1_MODE;
        duty_reg = REG_FAN1_DUTY;
    } else {
        mode_reg = REG_FAN2_MODE;
        duty_reg = REG_FAN2_DUTY;
    }

    if (!strcmp(arg, "auto")) {
        if (ec_write(mode_reg, 0) < 0 || ec_write(duty_reg, 0) < 0) {
            fprintf(stderr, "g1ec: EC write failed\n");
            return 1;
        }
        printf("fan%d returned to the board curve\n", fan);
        return 0;
    }

    char *end;
    long n = strtol(arg, &end, 10);
    if (*end || n < 0 || n > 100) {
        fprintf(stderr, "g1ec: duty must be 0-100 or 'auto'\n");
        return 1;
    }
    duty = (int)n;

    if (require_ec(force) < 0)
        return 1;
    if (ec_write(mode_reg, 1) < 0 || ec_write(duty_reg, (uint8_t)duty) < 0) {
        fprintf(stderr, "g1ec: EC write failed\n");
        return 1;
    }
    printf("fan%d manual at %d %%\n", fan, duty);
    return 0;
}

static int cmd_rgb(const char *arg, int force)
{
    uint8_t current;

    if (ec_read(REG_RGB, &current) < 0) {
        fprintf(stderr, "g1ec: EC read failed\n");
        return 1;
    }

    int on;
    if (!strcmp(arg, "on"))
        on = 1;
    else if (!strcmp(arg, "off"))
        on = 0;
    else if (!strcmp(arg, "toggle"))
        on = current ? 0 : 1;
    else {
        fprintf(stderr, "g1ec: rgb takes on|off|toggle\n");
        return 1;
    }

    if (require_ec(force) < 0)
        return 1;
    if (ec_write(REG_RGB, (uint8_t)on) < 0) {
        fprintf(stderr, "g1ec: EC write failed\n");
        return 1;
    }
    printf("RGB backlight %s\n", on ? "on" : "off");
    return 0;
}

static int cmd_restore(void)
{
    if (ec_write(REG_FAN1_MODE, 0) < 0 || ec_write(REG_FAN1_DUTY, 0) < 0 ||
        ec_write(REG_FAN2_MODE, 0) < 0 || ec_write(REG_FAN2_DUTY, 0) < 0) {
        fprintf(stderr, "g1ec: EC write failed\n");
        return 1;
    }
    printf("both fans returned to the board curve\n");
    return 0;
}

/* ------------------------------------------------------------- fan curves */

/* Ported from AutoFanController.cs. Highest of the two curves wins. */
static uint8_t interpolate(const int curve[][2], size_t n, double temp)
{
    if (temp <= curve[0][0])
        return (uint8_t)curve[0][1];
    if (temp >= curve[n - 1][0])
        return (uint8_t)curve[n - 1][1];

    for (size_t i = 0; i + 1 < n; i++) {
        int t0 = curve[i][0], d0 = curve[i][1];
        int t1 = curve[i + 1][0], d1 = curve[i + 1][1];
        if (temp < t0 || temp > t1)
            continue;
        double f = (temp - t0) / (double)(t1 - t0);
        return (uint8_t)(d0 + f * (d1 - d0) + 0.5);
    }
    return (uint8_t)curve[n - 1][1];
}

static const int cpu_curve[][2] = { {60, 10}, {75, 40}, {85, 70}, {95, 100} };
static const int board_curve[][2] = { {50, 10}, {65, 40}, {75, 70}, {85, 100} };

static volatile sig_atomic_t stop_requested;
static void on_signal(int sig) { (void)sig; stop_requested = 1; }

static int cmd_smart(int interval)
{
    int applied = 10;
    int first = 1;
    unsigned ticks = 0;

    if (require_ec(0) < 0)
        return 1;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);

    fprintf(stderr, "g1ec: smart fan curve active (Ctrl-C to stop)\n");

    while (!stop_requested) {
        int cpu = 0, board = 0;
        int have_cpu = read_u8(REG_CPU_TEMP, &cpu) == 0 && plausible_temp(cpu) && cpu > 0;
        int have_board = read_u8(REG_BOARD_TEMP, &board) == 0 &&
                         plausible_temp(board) && board > 0;

        if (!have_cpu && !have_board) {
            fprintf(stderr, "g1ec: no usable temperature sensor, forcing fans to 100%%\n");
            ec_write(REG_FAN1_MODE, 1);
            ec_write(REG_FAN1_DUTY, 100);
            ec_write(REG_FAN2_MODE, 1);
            ec_write(REG_FAN2_DUTY, 100);
            applied = 100;
            for (int slept = 0; slept < interval * 1000 && !stop_requested; slept += 100)
                usleep(100 * 1000);
            continue;
        }

        uint8_t target = 10;
        if (have_cpu) {
            uint8_t d = interpolate(cpu_curve, 4, cpu);
            if (d > target)
                target = d;
        }
        if (have_board) {
            uint8_t d = interpolate(board_curve, 4, board);
            if (d > target)
                target = d;
        }

        /* Failsafe: top of either curve means full speed, immediately. */
        if ((have_cpu && cpu >= 95) || (have_board && board >= 85))
            target = 100;

        uint8_t next;
        if (first || target >= applied) {
            next = target;
        } else {
            int step = applied - 5; /* ramp down gently */
            next = target > step ? target : (uint8_t)step;
        }
        first = 0;

        /* Re-assert periodically in case something else reset the EC. */
        if (++ticks % 30 == 0)
            next = target;

        if (next != applied) {
            if (ec_write(REG_FAN1_MODE, 1) < 0 ||
                ec_write(REG_FAN1_DUTY, next) < 0 ||
                ec_write(REG_FAN2_MODE, 1) < 0 ||
                ec_write(REG_FAN2_DUTY, next) < 0) {
                fprintf(stderr, "g1ec: EC write failed\n");
                break;
            }
            applied = next;
            fprintf(stderr, "g1ec: duty %d%% (target %d%%, CPU %d C, board %d C)\n",
                    applied, target, have_cpu ? cpu : -1,
                    have_board ? board : -1);
        }

        /* Sleep in small slices so SIGTERM is handled promptly. */
        for (int slept = 0; slept < interval * 1000 && !stop_requested; slept += 100)
            usleep(100 * 1000);
    }

    fprintf(stderr, "g1ec: restoring board fan curve\n");
    ec_write(REG_FAN1_MODE, 0);
    ec_write(REG_FAN1_DUTY, 0);
    ec_write(REG_FAN2_MODE, 0);
    ec_write(REG_FAN2_DUTY, 0);
    return 0;
}

/* -------------------------------------------------------------------- main */

static int parse_hex(const char *s, unsigned short *out)
{
    char *end;
    unsigned long v = strtoul(s, &end, 0);
    if (*end || v > 0xFFFF)
        return -1;
    *out = (unsigned short)v;
    return 0;
}

int main(int argc, char **argv)
{
    int dump = 0, force = 0, interval = 2;
    const char *pair = "ec2";

    /* Global options may appear before the command. */
    int i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(argv[i], "--dump")) {
            dump = 1;
        } else if (!strcmp(argv[i], "--force")) {
            force = 1;
        } else if (!strcmp(argv[i], "--pair") && i + 1 < argc) {
            pair = argv[++i];
        } else if (!strcmp(argv[i], "--cmd") && i + 1 < argc) {
            if (parse_hex(argv[++i], &ec_cmd) < 0) {
                fprintf(stderr, "g1ec: bad --cmd value\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--data") && i + 1 < argc) {
            if (parse_hex(argv[++i], &ec_data) < 0) {
                fprintf(stderr, "g1ec: bad --data value\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--interval") && i + 1 < argc) {
            interval = atoi(argv[++i]);
            if (interval < 1)
                interval = 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "g1ec: unknown option %s\n", argv[i]);
            usage(stderr);
            return 2;
        } else {
            break;
        }
    }

    if (!strcmp(pair, "legacy")) {
        ec_cmd = 0x66;
        ec_data = 0x62;
    } else if (!strcmp(pair, "ec2")) {
        /* defaults */
    } else {
        fprintf(stderr, "g1ec: --pair takes ec2 or legacy\n");
        return 2;
    }

    if (i >= argc) {
        usage(stderr);
        return 2;
    }
    const char *cmd = argv[i++];
    int nargs = argc - i;

    if (ec_open(ec_cmd, ec_data) < 0)
        return 1;

    int rc;
    if (!strcmp(cmd, "probe")) {
        rc = cmd_probe(dump || nargs > 0);
    } else if (!strcmp(cmd, "status")) {
        rc = cmd_status();
    } else if (!strcmp(cmd, "watch")) {
        int seconds = nargs > 0 ? atoi(argv[i]) : 10;
        int interval = nargs > 1 ? atoi(argv[i + 1]) : 500;
        int from = nargs > 2 ? (int)strtol(argv[i + 2], NULL, 0) : 0;
        int to = nargs > 3 ? (int)strtol(argv[i + 3], NULL, 0) : 255;

        rc = cmd_watch(seconds, interval, from, to);
    } else if (!strcmp(cmd, "trace")) {
        if (nargs < 1) {
            fprintf(stderr, "usage: g1ec trace REG[,REG...] [SEC] [MS]\n");
            rc = 2;
        } else {
            int seconds = nargs > 1 ? atoi(argv[i + 1]) : 10;
            int interval = nargs > 2 ? atoi(argv[i + 2]) : 100;

            rc = cmd_trace(argv[i], seconds, interval);
        }
    } else if (!strcmp(cmd, "fan")) {
        if (nargs < 2 || (strcmp(argv[i], "1") && strcmp(argv[i], "2"))) {
            fprintf(stderr, "usage: g1ec fan <1|2> <0-100|auto>\n");
            rc = 2;
        } else {
            rc = cmd_fan(atoi(argv[i]), argv[i + 1], force);
        }
    } else if (!strcmp(cmd, "boost")) {
        rc = require_ec(force) < 0 ? 1 : 0;
        if (rc == 0) {
            if (ec_write(REG_FAN1_MODE, 1) < 0 ||
                ec_write(REG_FAN1_DUTY, 100) < 0 ||
                ec_write(REG_FAN2_MODE, 1) < 0 ||
                ec_write(REG_FAN2_DUTY, 100) < 0) {
                fprintf(stderr, "g1ec: EC write failed\n");
                rc = 1;
            } else {
                printf("both fans at 100 %%\n");
            }
        }
    } else if (!strcmp(cmd, "rgb")) {
        if (nargs < 1) {
            fprintf(stderr, "usage: g1ec rgb <on|off|toggle>\n");
            rc = 2;
        } else {
            rc = cmd_rgb(argv[i], force);
        }
    } else if (!strcmp(cmd, "restore")) {
        rc = cmd_restore();
    } else if (!strcmp(cmd, "smart")) {
        /* also accept --interval after the command */
        for (int j = i; j < argc; j++) {
            if (!strcmp(argv[j], "--interval") && j + 1 < argc) {
                interval = atoi(argv[++j]);
                if (interval < 1)
                    interval = 1;
            }
        }
        rc = cmd_smart(interval);
    } else {
        fprintf(stderr, "g1ec: unknown command '%s'\n", cmd);
        usage(stderr);
        rc = 2;
    }

    ec_close();
    return rc;
}
