#ifndef HW_ARM_IPOD_TOUCH_PKE_H
#define HW_ARM_IPOD_TOUCH_PKE_H

#include "qemu/osdep.h"
#include "hw/core/platform-bus.h"
#include "hw/core/hw-error.h"
#include "exec/hwaddr.h"
#include "system/memory.h"

#define TYPE_IPOD_TOUCH_PKE                "ipodtouch.pke"
OBJECT_DECLARE_SIMPLE_TYPE(IPodTouchPKEState, IPOD_TOUCH_PKE)

#define REG_PKE_START     0x8
#define REG_PKE_SEG_SIZE  0x14
#define REG_PKE_SWRESET   0x24
#define REG_PKE_SEG_START 0x800

typedef struct IPodTouchPKEState {
	SysBusDevice busdev;
    MemoryRegion iomem;
    uint8_t segments[2048];
    uint8_t modulus[256];
    uint32_t modulus_size, key_len, seg_id, seg_sign;
    uint32_t seg_size_reg;
    uint32_t segment_size;
    /* The Montgomery radix inverse for inverse_modulus at inverse_bits, derived
     * and not snapshot state: a signature check is hundreds of products against
     * one modulus. */
    struct bignum_st *radix_inverse;
    uint8_t inverse_modulus[256];
    uint32_t inverse_size, inverse_bits;
} IPodTouchPKEState;

#endif