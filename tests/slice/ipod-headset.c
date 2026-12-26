/* A headset goes into the iPod touch 2G's and 3G's jack, without a guest: what their drivers read of the headset
 * controller and the PMU, in the order 7E18's do, up to the one-button microphone that gives the iPod an audio input;
 * and what they read once it is out again. The D1759's jack input flips its active level at each event.
 *
 * SLICE hw/arm/ipod_touch_cd3272_mikey.c typedef MikeyChip
 * SLICE hw/arm/ipod_touch_cd3272_mikey.c range #define MIKEY_MODE_DETECT | /* -trace
 * SLICE hw/arm/ipod_touch_cd3272_mikey.c fn mikey_update mikey_set_headset cd3272_mikey_event cd3272_mikey_recv cd3272_mikey_send
 * SLICE:pmu hw/arm/ipod_touch_pcf50633_pmu.c fn pmu_gpio_active pmu_gpio_status pmu_set_gpio
 * CFLAGS -Wall -Werror -Wno-comment
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { bool headphones; } CS42L58State;
typedef struct { uint8_t gpio, event_count, regs[256]; } Pcf50633State;
static int latched[32];
static unsigned pmu_event_base(Pcf50633State *s) { return 1; }
static void pmu_latch_event(Pcf50633State *s, unsigned event, uint8_t bits)
{
    latched[(event - 1) * 8 + __builtin_ctz(bits)]++;
}
#include "pmu.h"

typedef const int *qemu_irq;
static Pcf50633State pmu;
static void qemu_set_irq(qemu_irq irq, int level) { if (irq) pmu_set_gpio(&pmu, *irq, level); }
typedef struct {
    uint32_t cmd;
    bool addressing, headset, is_cd3282;
    uint8_t regs[16];
    qemu_irq interrupt, jack;
    CS42L58State *codec;
} CD3272MikeyState;
typedef CD3272MikeyState I2CSlave, Object;
typedef char Error;
enum i2c_event { I2C_START_RECV, I2C_START_SEND };
#define CD3272MIKEY(o) (o)
#define mikey_trace() false
#define TRACE_PRINTF(...) ((void)0)
#include "slice.h"

static CD3272MikeyState m;
static void w(uint8_t reg, uint8_t value)
{
    cd3272_mikey_event(&m, I2C_START_SEND);
    cd3272_mikey_send(&m, reg);
    cd3272_mikey_send(&m, value);
}
static uint8_t r(uint8_t reg)
{
    cd3272_mikey_event(&m, I2C_START_SEND);
    cd3272_mikey_send(&m, reg);
    cd3272_mikey_event(&m, I2C_START_RECV);
    return cd3272_mikey_recv(&m);
}

int main(void)
{
    CS42L58State codec = {0};

    /* the iPod touch 2G: the CD3272, the jack's switch on the D1759 */
    pmu = (Pcf50633State) {.event_count = 3, .regs[0x0c] = 0x01, .regs[0x0e] = 0x90};
    m = (CD3272MikeyState) {.interrupt = &(int) {7}, .jack = &(int) {2}, .codec = &codec};
    mikey_update(&m);
    w(3, 0xff);
    assert(!r(6) && !pmu_gpio_status(&pmu, 0) && !pmu_gpio_status(&pmu, 2));
    memset(latched, 0, sizeof(latched));
    mikey_set_headset(&m, true, NULL);
    mikey_set_headset(&m, true, NULL);
    assert(latched[0x16] == 1 && !latched[0x0e] && codec.headphones);
    assert(pmu_gpio_status(&pmu, 0) == 4);
    pmu.regs[0x0c] = 0x09;                          /* active when it is out, from now */
    assert(!pmu_gpio_status(&pmu, 0));
    w(0, 0xaf);                                     /* what is it? */
    assert(!latched[0x0e]);
    w(3, 0xe7);
    assert(latched[0x0e] == 1 && pmu_gpio_status(&pmu, 2) == 4);
    assert(r(6) == 0x10 && r(4) == 0x04 && !r(6) && !pmu_gpio_status(&pmu, 2));
    mikey_set_headset(&m, false, NULL);
    assert(latched[0x16] == 2 && pmu_gpio_status(&pmu, 0) == 4 && !codec.headphones && !r(4));

    /* the 3G: the CD3282 has the switch, its registers read several at a time, on the D1755 */
    pmu = (Pcf50633State) {.event_count = 4};
    m = (CD3272MikeyState) {.is_cd3282 = true, .interrupt = &(int) {7}, .codec = &codec};
    mikey_update(&m);
    w(9, 0xfc);
    w(8, 0xff);
    assert(!r(0xe) && !r(0xc));
    memset(latched, 0, sizeof(latched));
    mikey_set_headset(&m, true, NULL);
    assert(latched[0x17] == 1 && !pmu_gpio_status(&pmu, 2));
    assert(r(0xe) == 0x03 && pmu_gpio_status(&pmu, 2) == 0x80);
    w(0, 0xbf);
    w(9, 0xe4);
    assert(r(0xe) == 0x10 && !r(0x8a) && !cd3272_mikey_recv(&m) && cd3272_mikey_recv(&m) == 0x0a);
    mikey_set_headset(&m, false, NULL);
    assert(r(0xe) == 0x03 && !r(0xc));
    return 0;
}
