/* Exercise production armv7/A6 hypercall dispatchers (ipad1, s5l8920, s5l8950)
 * for it_typein UI calls (QC_UI_POLL..QC_AG_UI_ROUTE, QC_UI_LINK) and it_install's: every board routes them
 * to ipod_agent_call instead of refusing with EPERM/ENOSYS, and QC_AG_UI_ROUTE
 * supplies a fresh random cookie candidate.
 * SLICE hw/arm/ipad1.c fn ipad1_qemu_call
 * SLICE hw/arm/s5l8920.c fn s5l8920_qemu_call
 * SLICE hw/arm/s5l8950.c fn a6_qemu_call
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define g_autofree
#define g_malloc malloc

enum {
    QC_GLES = 0x100,
    QC_GLES_PING = 0x101,
    QC_GLES_PING_MAGIC = 0x51474c45,
    QC_AG_HELLO = 0x160,
    QC_AG_POLL = 0x161,
    QC_AG_READ = 0x162,
    QC_AG_WRITE = 0x163,
    QC_AG_DONE = 0x164,
    QC_AG_HOSTTIME = 0x165,
    QC_UI_POLL = 0x166,
    QC_UI_READ = 0x167,
    QC_UI_WRITE = 0x168,
    QC_UI_DONE = 0x169,
    QC_AG_UI_ROUTE = 0x16a,
    QC_AG_STREAM_READ = 0x16b,
    QC_AG_STREAM_DONE = 0x16c,
    QC_UI_LINK = 0x16d,
    QC_ERR_ENOSYS = 78,
    QEMU_CLOCK_REALTIME = 0,
};

typedef struct {
    int unused;
} CPUARMState;
typedef struct {
    int unused;
} ARMCPRegInfo;
typedef struct {
    int unused;
} CPUState;
typedef struct {
    int id;
} IPodAgent;

typedef struct {
    uint64_t token;
    uint32_t buffer_guest_ptr;
    uint32_t offset;
    uint32_t length;
} QCallAg;

typedef struct {
    uint32_t call_number;
    int64_t retval;
    int32_t error;
    union {
        QCallAg ag;
        int gles;
    } args;
} qemu_call_t;

typedef struct {
    IPodAgent *agent;
    int pb;
    int pkg;
    bool restore_image;
    int restore_fd;
    uint64_t restore_size;
} FakeMachine;

typedef FakeMachine IPad1MachineState;
typedef FakeMachine S5L8920MachineState;
typedef FakeMachine S5L8950State;

static FakeMachine fake_machine;
static qemu_call_t current_qcall;
static unsigned agent_calls;
static uint32_t last_op;
static uint64_t last_candidate;
static unsigned random_calls;

static CPUState *env_cpu(CPUARMState *env) { return (CPUState *)env; }
static void *qdev_get_machine(void) { return &fake_machine; }
static IPad1MachineState *IPAD1_MACHINE(void *m) { return m; }
static S5L8920MachineState *S5L8920_MACHINE(void *m) { return m; }
static S5L8950State *S5L8950_MACHINE(void *m) { return m; }
static int64_t qemu_clock_get_ms(int clock) { return 1000; }
static uint64_t qemu_call_space(CPUARMState *env) { return 0x42; }
static int guest_copy(void *opaque, uint32_t addr, void *buf, size_t len,
                      bool is_write)
{
    return 0;
}

static bool qemu_call_rw(CPUState *cs, uint64_t value, qemu_call_t *q,
                         bool write)
{
    if (write) {
        current_qcall = *q;
    } else {
        *q = current_qcall;
    }
    return false;
}

static bool qemu_call_refused(IPodAgent *a, CPUARMState *env, qemu_call_t *q)
{
    return false;
}

static int64_t qc_handle_gles(CPUState *cs, int *gles) { return 0; }

static void qemu_guest_getrandom_nofail(void *buf, size_t len)
{
    random_calls++;
    memset(buf, 0x5a, len);
}

static int64_t ipod_agent_call(IPodAgent *a, uint32_t op, uint64_t token,
                               uint32_t buf, uint32_t off, uint32_t len,
                               int64_t now, uint64_t candidate, uint64_t space,
                               void *copy, void *opaque)
{
    agent_calls++;
    last_op = op;
    last_candidate = candidate;
    return 1;
}

static bool guest_pb_call(int *pb, CPUState *cs, qemu_call_t *q, int32_t *err)
{
    return false;
}
static bool guest_pkg_call(int *pkg, CPUState *cs, qemu_call_t *q, int32_t *err)
{
    return false;
}


#include "slice.h"

static void check_dispatcher(const char *name,
                             void (*fn)(CPUARMState *, const ARMCPRegInfo *,
                                        uint64_t))
{
    CPUARMState env = {0};
    const uint32_t ops[] = {
        QC_UI_POLL, QC_UI_READ, QC_UI_WRITE, QC_UI_DONE, QC_AG_UI_ROUTE, QC_AG_STREAM_READ, QC_AG_STREAM_DONE, QC_UI_LINK
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        agent_calls = 0;
        last_op = 0;
        last_candidate = 0;
        random_calls = 0;
        memset(&current_qcall, 0, sizeof(current_qcall));
        current_qcall.call_number = ops[i];
        fn(&env, NULL, 0);
        assert(agent_calls == 1);
        assert(last_op == ops[i]);
        assert(current_qcall.retval == 1);
        assert(current_qcall.error == 0);
        if (ops[i] == QC_AG_UI_ROUTE) {
            assert(random_calls == 1 && last_candidate != 0);
        } else {
            assert(random_calls == 0 && last_candidate == 0);
        }
    }
    printf("ok %s\n", name);
}

int main(void)
{
    IPodAgent agent = {1};
    fake_machine.agent = &agent;
    fake_machine.restore_fd = -1;
    check_dispatcher("ipad1", ipad1_qemu_call);
    check_dispatcher("s5l8920", s5l8920_qemu_call);
    check_dispatcher("s5l8950", a6_qemu_call);
    puts("PASS: armv7 and A6 route QC_UI_* and QC_AG_UI_ROUTE to ipod_agent_call");
}
