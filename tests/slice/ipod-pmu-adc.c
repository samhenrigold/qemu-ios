/* D1759 conversion sequencing, event masks and read-to-clear interrupt levels.
 *
 * SLICE include/hw/arm/ipod_touch_pcf50633_pmu.h define PMU_
 * SLICE hw/arm/ipod_touch_pcf50633_pmu.c range static const uint16_t battery_curve | unsigned pcf50633_adc_for_level(
 * SLICE include/hw/arm/ipod_touch_pcf50633_pmu.h typedef Pcf50633State
 * SLICE hw/arm/ipod_touch_pcf50633_pmu.c fn pmu_update_backlight pmu_event_base pmu_event_count pmu_mask_base pmu_set_ap_power pmu_update_irq pmu_latch_event pmu_adc_complete pcf50633_adc_for_level pcf50633_level_for_adc pmu_charge_active pmu_apply_battery_adc pcf50633_update_battery pcf50633_set_battery_adc pcf50633_set_battery_level pcf50633_set_battery_drain pcf50633_set_charging_mode pcf50633_set_usb_cable pcf50633_set_exton1 pmu_adc_command pcf_adc_command pmu_bcd pmu_rtc_base pmu_rtc_now pmu_bcd_rtc_read pmu_gpio_active pmu_gpio_status pmu_set_gpio pcf50633_recv pcf50633_guest_shutdown_confirmed pcf50633_guest_shutdown pcf50633_send pmu_backlight_level pcf50633_reset pcf50633_post_load pcf50633_init
 */
#include <assert.h>
#define trace_event_get_state_backends(id) 0
#define TRACE_PRINTF(fn, ...) do { if (0) printf(__VA_ARGS__); } while (0)
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <errno.h>
typedef struct {int unused;} I2CSlave;
typedef struct {bool pending;int64_t deadline;} QEMUTimer;
typedef int *qemu_irq;
static void qemu_get_timedate(struct tm *tm, int offset) { time_t t = time(NULL) + offset; gmtime_r(&t, tm); }
#define mktimegm timegm
typedef void Object;
#define DEVICE(p) (p)
static int init_irq;
static QEMUTimer init_timer;
static void qdev_init_gpio_out(void *object, qemu_irq *irq, int count) { *irq=&init_irq; }
static void qdev_init_gpio_in_named(void *object, void (*set)(void *, int, int), const char *name, int count) {}
static void qdev_init_gpio_out_named(void *object, qemu_irq *irq, const char *name, int count) { *irq=NULL; }
static QEMUTimer *timer_new_ns(int clock, void (*callback)(void *), void *opaque) { return &init_timer; }
#define MAX(a,b) ((a)>(b)?(a):(b))
#define MIN(a,b) ((a)<(b)?(a):(b))
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define PCF50633(s) ((Pcf50633State *)(s))
#define QEMU_CLOCK_VIRTUAL 0
#define qatomic_read(p) (*(p))
#define qatomic_set(p,v) (*(p)=(v))
#define SHUTDOWN_CAUSE_GUEST_SHUTDOWN 1
static bool guest_shutdown_confirmed;
static int64_t now;
static void qemu_set_irq(int *irq,int value) { *irq=!!value; }
static int64_t qemu_clock_get_ns(int clock) { return now; }
static void timer_del(QEMUTimer *t) { t->pending=false; }
static void timer_mod(QEMUTimer *t,int64_t at) { t->pending=true;t->deadline=at; }
static bool pmu_trace(void) { return false; }
static void pmu_trace_access(const char *s,uint8_t r,uint8_t v) {}
static int brightness=-1;
static void lcd_changebrightness(uint8_t value) { brightness=value; }
static void qemu_system_shutdown_request(int cause) {}
static void ios_backlight_register(int (*level)(void *), void *opaque) {}
typedef struct Pcf50633State DeviceState;
/* The pcf50633_properties defaults this test does not set itself. */
#define PROPS .event_count=3,.adc_reg=PMU_ADC_CONTROL,.brick_mux=0xff,.rtc_reg=PMU_RTC_COUNTER
#include "slice.h"

static void wr(Pcf50633State *s,uint8_t reg,uint8_t value) {
    s->addressing=true;pcf50633_send((I2CSlave*)s,reg);pcf50633_send((I2CSlave*)s,value);
}
static unsigned rd(Pcf50633State *s,uint8_t reg) {
    s->curreg=reg;return pcf50633_recv((I2CSlave*)s);
}
static void advance(Pcf50633State *s) {
    assert(s->adc_timer->pending);now=s->adc_timer->deadline;
    s->adc_timer->pending=false;pmu_adc_complete(s);
}
int main(void) {
    Pcf50633State initial={PROPS};pcf50633_init(&initial);pcf50633_reset(&initial);
    /* The dock ID has its own open-circuit input, independent of USB/battery. */
    assert(initial.adc_values[3]==1023 && initial.adc_values[4]==850);
    wr(&initial,0x40,0x23);assert(!init_timer.pending);
    wr(&initial,0x40,0x13);advance(&initial);
    assert(rd(&initial,0x41)==3 && rd(&initial,0x42)==255);
    pcf50633_set_usb_cable(&initial,true);pcf50633_reset(&initial);
    assert(initial.adc_values[3]==1023);
    /* usb-status-reg/-bits at their property defaults: the D1759's power-source status 0x04 bit 3 */
    int irq=0;QEMUTimer timer={0};Pcf50633State s={PROPS,.irq=&irq,.adc_timer=&timer,.usb_status_reg=0x04,.usb_status_bits=0x08,.shutdown_reg=PMU_SHUTDOWN_REG};
    pcf50633_reset(&s);
    wr(&s,0x40,0x23);assert(!timer.pending && !irq && !s.regs[2]);
    const unsigned counts[]={0,1,3,4,850,1022,1023};
    for (unsigned i=0;i<sizeof(counts)/sizeof(*counts);i++) {
        s.adc_values[4]=counts[i];wr(&s,0x40,0x14);
        assert(timer.pending && !irq);
        s.adc_values[4]=0; /* conversion samples its selected input */
        advance(&s);assert(s.regs[2]==0x20 && !irq);
        assert(rd(&s,0x41)==(counts[i]&3));
        assert(pcf50633_recv((I2CSlave*)&s)==(counts[i]>>2));
        assert(!(rd(&s,0x40)&0x10));
        wr(&s,0x08,0xdf);assert(irq); /* unmask an already completed conversion */
        assert(rd(&s,1)==0 && irq);
        assert(pcf50633_recv((I2CSlave*)&s)==0x20 && !irq);
        assert(pcf50633_recv((I2CSlave*)&s)==0);
        wr(&s,0x08,0xff);
    }
    wr(&s,0x40,0x14);wr(&s,0x40,0);assert(!timer.pending);
    pmu_latch_event(&s,1,8);pmu_latch_event(&s,3,0x40);
    assert(!irq);wr(&s,7,0xf7);assert(irq);
    assert(rd(&s,3)==0x40 && irq);assert(rd(&s,1)==8 && !irq);
    pcf50633_set_usb_cable(&s,true);assert(rd(&s,4)&8);assert(irq);
    assert(rd(&s,1)==8 && !irq);
    assert(rd(&s,5)&6);
    wr(&s,0x0a,8);assert(!(rd(&s,5)&6));
    wr(&s,0x0a,0);assert(rd(&s,5)&6);
    pcf50633_set_usb_cable(&s,true);assert(!irq); /* no repeated edge */
    wr(&s,4,0xff); /* software cannot override the live cable input */
    pcf50633_set_usb_cable(&s,false);assert(!(rd(&s,4)&8) && irq);
    assert(!(rd(&s,5)&6));
    wr(&s,0x4b,0x55);wr(&s,0x57,0xaa); /* these are not ADC status registers */
    assert(rd(&s,0x4b)==0x55 && rd(&s,0x57)==0xaa);
    irq=0;pcf50633_post_load(&s,2);assert(irq);
    wr(&s,0x40,0x14);s.regs[0x64]=0x31;s.regs[PMU_STANDBY_CMD]=0x90;s.regs[PMU_SHUTDOWN_REG]=0x11;pcf50633_reset(&s);
    assert(s.regs[PMU_SHUTDOWN_REG]==0x10);
    assert(s.regs[PMU_STANDBY_CMD]==0);
    assert(!irq && !timer.pending && s.regs[0x64]==0x31);
    assert(s.regs[7]==0xff && s.regs[8]==0xff && s.regs[9]==0xff);
    /* rtc-bcd (the S5L8900's PCF5063x): ADCC1 0x54 converts at once, BATVOLT at 5 mV a count (3.5-4.2 V over the
     * battery level), into ADCS1/ADCS3 with ADCS3's ready bit, and latches INT3 ADCRDY; another channel reads 0 */
    int pirq=0;QEMUTimer ptimer={0};Pcf50633State pcf={PROPS,.irq=&pirq,.adc_timer=&ptimer,.rtc_bcd=true,.shutdown_reg=0x0c};
    pcf50633_reset(&pcf);pcf50633_set_battery_adc(&pcf,850);
    unsigned mv=3500+7*pcf50633_level_for_adc(pcf.adc_values[4]),sample=mv/5;
    wr(&pcf,0x54,0x0c);assert(!(rd(&pcf,0x57)&0x80) && !(pcf.regs[PMU_PCF_INT3]&PMU_PCF_INT3_ADCRDY)); /* no start bit */
    wr(&pcf,0x54,0x0d);assert(!ptimer.pending);
    assert(rd(&pcf,0x55)==sample>>2 && rd(&pcf,0x57)==(0x80|(sample&3)) && !(rd(&pcf,0x54)&1));
    assert(pcf.regs[PMU_PCF_INT3]&PMU_PCF_INT3_ADCRDY);
    assert(((rd(&pcf,0x55)<<2|(rd(&pcf,0x57)&3))*30000/6000)/10==mv/10); /* iBoot-320's mV: counts * 30000 / 6000 */
    wr(&pcf,0x54,0x1d);assert(rd(&pcf,0x55)==0 && rd(&pcf,0x57)==0x80);
    unsigned last=0;
    for(unsigned i=0;i<=100;i++) {
        unsigned count=pcf50633_adc_for_level(i);
        assert(count>=last && count<=1023);last=count;
    }
    assert(pcf50633_adc_for_level(20)==660);
    assert(pcf50633_adc_for_level(60)==726);
    assert(pcf50633_adc_for_level(100)==870);
    assert(pcf50633_level_for_adc(660)==20);
    assert(pcf50633_level_for_adc(726)==60);
    assert(pcf50633_level_for_adc(870)==100);
    pcf50633_set_battery_adc(&s,850);pcf50633_set_usb_cable(&s,true);
    assert(rd(&s,5)&6);
    wr(&s,9,0xfb);pcf50633_set_charging_mode(&s,2);
    assert(!(rd(&s,5)&6) && irq);assert(rd(&s,3)==4);
    pcf50633_set_charging_mode(&s,0);assert(rd(&s,5)&6);rd(&s,3);
    pcf50633_set_battery_adc(&s,870);assert(!(rd(&s,5)&6) && irq);rd(&s,3);
    pcf50633_set_charging_mode(&s,1);assert(rd(&s,5)&6);rd(&s,3);
    pcf50633_set_usb_cable(&s,false);assert(!(rd(&s,5)&6));
    /* Fractional drain uses virtual time and retains fractions across ADC polls. */
    pcf50633_set_battery_level(&s,60);
    pcf50633_set_usb_cable(&s,true);
    pcf50633_set_charging_mode(&s,2);
    pcf50633_set_battery_drain(&s,1);
    now+=30000000000LL;pcf50633_update_battery(&s);
    assert(fabs(s.drain_level-59.5)<1e-9);
    now+=30000000000LL;pcf50633_update_battery(&s);
    assert(fabs(s.drain_level-59)<1e-9 && s.adc_values[4]==pcf50633_adc_for_level(59));
    pcf50633_update_battery(&s);assert(s.drain_level==59); /* Paused clock. */
    pcf50633_set_charging_mode(&s,0);
    now+=60000000000LL;pcf50633_update_battery(&s);assert(s.drain_level==59);
    pcf50633_set_usb_cable(&s,false);
    pcf50633_set_battery_drain(&s,0.5);
    now+=120000000000LL;pcf50633_update_battery(&s);assert(s.drain_level==58);
    pcf50633_set_battery_drain(&s,0);
    now+=3600000000000LL;pcf50633_update_battery(&s);assert(s.drain_level==58);
    now-=100;pcf50633_update_battery(&s);assert(s.drain_level==58);
    pcf50633_set_battery_drain(&s,100);
    now+=60000000000LL;pcf50633_update_battery(&s);
    assert(!s.drain_level && s.adc_values[4]==pcf50633_adc_for_level(0));
    pcf50633_set_battery_level(&s,100);pcf50633_set_usb_cable(&s,true);
    now+=60000000000LL;pcf50633_update_battery(&s);assert(s.drain_level==100);
    s.drain_rate=NAN;assert(pcf50633_post_load(&s,4)==-EINVAL);
    s.drain_rate=0;s.drain_level=101;assert(pcf50633_post_load(&s,4)==-EINVAL);
    assert(!pcf50633_post_load(&s,3) && s.drain_rate==0 && s.drain_level==100);
    s.drain_rate=0.25;s.drain_level=55.125;
    uint64_t saved_rate=s.drain_rate_bits,saved_level=s.drain_level_bits;
    s.drain_rate=s.drain_level=0;s.drain_rate_bits=saved_rate;s.drain_level_bits=saved_level;
    assert(!pcf50633_post_load(&s,4) && s.drain_rate==0.25 && s.drain_level==55.125);
    /* Backlight, D1759 defaults: the 0x30 level while 0x10 bit 6 is on. */
    Pcf50633State d={PROPS,.irq=&irq,.adc_timer=&timer,.backlight_enable_reg=PMU_LDO_ENABLE,
                     .backlight_enable_bit=PMU_LDO_BACKLIGHT,.backlight_level_reg=PMU_DSBL1};
    pcf50633_reset(&d);assert(d.regs[PMU_LDO_ENABLE]&PMU_LDO_BACKLIGHT);
    wr(&d,PMU_DSBL1,0x40);assert(brightness==0x40);
    wr(&d,PMU_LDO_ENABLE,0xa0);assert(brightness==0);
    wr(&d,PMU_LDO_ENABLE,0xe0);assert(brightness==0x40);
    /* The 1G's PCF50633 (1.x): LEDENA 0x29 bit 0, LEDOUT not rendered. 4B1's lock: LEDOUT 1, LEDDIM 1, LEDENA 0. */
    Pcf50633State p={PROPS,.irq=&irq,.adc_timer=&timer,.backlight_enable_reg=0x29,.backlight_enable_bit=1};
    pcf50633_reset(&p);
    wr(&p,0x28,0x05);wr(&p,0x29,0x01);assert(brightness==255);
    wr(&p,0x28,0x01);wr(&p,0x2b,0x01);assert(brightness==255);
    wr(&p,0x29,0x00);assert(brightness==0);
    wr(&p,0x30,0x40);wr(&p,0x10,0xff);assert(brightness==0); /* the D1759's registers mean nothing here */
    wr(&p,0x29,0x01);assert(brightness==255);
    /* PCF50635: five independent status/mask pairs, including the two
     * registers which the D1759 treats as power-source status. */
    Pcf50633State n={PROPS,.irq=&irq,.adc_timer=&timer,.rtc_bcd=true,
                     .shutdown_reg=0x0c,.usb_status_reg=0x4b,.usb_status_bits=3};
    pcf50633_reset(&n);
    for(unsigned i=0;i<5;i++) {
        assert(n.regs[2+i]==0 && n.regs[7+i]==0xff);
        pmu_latch_event(&n,2+i,0x40);assert(!irq);
        wr(&n,7+i,0xbf);assert(irq);
        assert(rd(&n,2+i)==0x40 && !irq);
        assert(rd(&n,2+i)==0);
        wr(&n,7+i,0xff);
    }
    pcf50633_set_exton1(&n,true);assert(!irq);
    pcf50633_set_exton1(&n,true);assert(n.regs[3]==4);
    pcf50633_set_exton1(&n,false);assert(n.regs[3]==12);
    wr(&n,8,0xfb);assert(irq);assert(rd(&n,3)==12 && !irq);
    pcf50633_set_usb_cable(&n,true);assert(rd(&n,0x4b)==3);
    assert(rd(&n,2)==4 && !irq);
    pcf50633_set_usb_cable(&n,false);assert(rd(&n,0x4b)==0 && rd(&n,2)==8);
    assert(pcf50633_post_load(&n,4)==-EINVAL);
    pmu_latch_event(&n,6,1);wr(&n,11,0xfe);assert(irq);
    irq=0;assert(pcf50633_post_load(&n,5)==0 && irq);
    n.regs[12]=1;pcf50633_reset(&n);assert(!irq && n.regs[12]==0);
    for(unsigned i=0;i<5;i++) assert(n.regs[2+i]==0 && n.regs[7+i]==0xff);
    /* battery-swi-reg/-bits: the D1755's status C 0x07 bit 5, the gas gauge's SWI line, reads
     * high whatever is stored; unset (the default) leaves the register as stored. */
    {
        Pcf50633State g={PROPS,.irq=&irq,.adc_timer=&timer,.shutdown_reg=0x0d,.event_count=4,
                         .battery_swi_reg=0x07,.battery_swi_bits=0x20};
        pcf50633_reset(&g);
        assert(rd(&g,0x07)==0x20);
        g.regs[0x07]=0x01;assert(rd(&g,0x07)==0x21);
        g.battery_swi_bits=0;assert(rd(&g,0x07)==0x01);
    }
    puts("PASS: PCF50635 five-bank IRQs, EXTON1 edges, cable events and snapshot rejection; backlight enable/level per register map; D1759 ADC settling/conversion, ten-bit results, masks, cable events, reset, fractional drain and migration; the battery SWI input");
}
