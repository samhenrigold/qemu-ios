/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * On a board with a gyro, gravity and magnetic north turn with the device as its gyro says it turns, in every change of
 * pose and heading, and a heading set is the heading reached: locationd (5.x on) takes any difference for the unit's own
 * magnetism, and its compass reads off for good.
 *
 * SLICE include/hw/arm/ipod_touch_lis302dl.h typedef LIS302DLState
 * SLICE hw/arm/ipod_touch_lis302dl.c define LIS_MOTION_NS_PER_RAD
 * SLICE hw/arm/ipod_touch_lis302dl.c fn lis302dl_mounted lis302dl_moving lis302dl_progress lis302dl_turned
 * SLICE hw/arm/ipod_touch_lis302dl.c fn lis302dl_gravity lis302dl_down_and_north lis302dl_motion_rate
 * SLICE hw/arm/ipod_touch_lis302dl.c fn lis302dl_set_heading lis302dl_start_motion lis302dl_apply_attitude
 * CFLAGS -I$ROOT/include
 */
#include <assert.h>
#include "hw/arm/ipod-attitude.h"
typedef int I2CSlave;
typedef void *qemu_irq;
#define QEMU_CLOCK_VIRTUAL 0
static int64_t now_ns = 1000000000;
static int64_t qemu_clock_get_ns(int clock) { return now_ns; }
#include "slice.h"

/* dv/dt = -w x v, by a central difference, all the way through a turn, which ends where it was going. */
static void check_turn(LIS302DLState *s)
{
    const int64_t h = 100000;
    int64_t end = s->motion_start_ns + s->motion_ns;
    double g[2][3], n[2][3];
    int moving = 0;

    lis302dl_down_and_north(s, end - 1, g[0], n[0]);
    lis302dl_down_and_north(s, end, g[1], n[1]);
    for (int i = 0; i < 3; i++) {
        assert(fabs(g[1][i] - g[0][i]) < 1e-4 && fabs(n[1][i] - n[0][i]) < 1e-4);
    }
    for (now_ns += h; ; now_ns += 5000000) {
        double v0[2][3], v[2][3], v1[2][3], w[3];

        lis302dl_down_and_north(s, now_ns - h, v0[0], v0[1]);
        lis302dl_down_and_north(s, now_ns, v[0], v[1]);
        lis302dl_down_and_north(s, now_ns + h, v1[0], v1[1]);
        if (!lis302dl_motion_rate(s, now_ns + h, w)) {
            break;
        }
        lis302dl_motion_rate(s, now_ns, w);
        moving++;
        for (int k = 0; k < 2; k++) {
            for (int i = 0; i < 3; i++) {
                int a = (i + 1) % 3, b = (i + 2) % 3;
                double dv = (v1[k][i] - v0[k][i]) / (2 * h / 1e9);

                assert(fabs(dv + w[a] * v[k][b] - w[b] * v[k][a]) < 1e-3);
            }
        }
        assert(fabs(v[0][0] * v[1][0] + v[0][1] * v[1][1] + v[0][2] * v[1][2]) < 1e-9);
    }
    assert(moving > 10 || s->motion_angle < 0.01);     /* a heading the pose had already left it at */
}

int main(void)
{
    static const struct { double pitch, roll; bool flat; } poses[] = {
        { 0, 90, false }, { 0, 180, false }, { 0, -90, false }, { 0, 0, true }, { 40, 30, true }, { 0, 0, false },
    };
    LIS302DLState s = { .motion_start_ns = -1 };
    double g[3], n[3];

    assert(lis302dl_apply_attitude(&s, 0, 0, false));
    s.motion = true;
    for (int p = 0; p < 6; p++) {
        assert(lis302dl_apply_attitude(&s, poses[p].pitch, poses[p].roll, poses[p].flat));
        check_turn(&s);
        for (int heading = 90; heading <= 360; heading += 90) {
            lis302dl_set_heading(&s, heading % 360);
            check_turn(&s);
            lis302dl_down_and_north(&s, now_ns, g, n);
            assert(fabs(remainder(ipod_attitude_heading(g, true, n) - heading, 360)) < 0.01);
        }
    }
    /* Upright, facing east: north is to the left of who looks at the screen, and the device's back is what faces. */
    lis302dl_set_heading(&s, 90);
    lis302dl_down_and_north(&s, now_ns + 1000000000, g, n);
    assert(fabs(n[0] + 1) < 1e-6);
    puts("ok");
    return 0;
}
