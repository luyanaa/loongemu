/*
 * fpu/softfloat-types.h -- freestanding subset of QEMU's softfloat type
 * declarations. The bare build never links the real softfloat library; it
 * only needs the type names latx/compat/cpu.h references so the retained
 * register-state structures compile.
 */
#ifndef SOFTFLOAT_TYPES_H
#define SOFTFLOAT_TYPES_H

#include <stdint.h>

typedef uint16_t float16;
typedef uint32_t float32;
typedef uint64_t float64;

typedef struct {
    uint64_t low;
    uint16_t high;
} floatx80;

/*
 * Rounding-status container. The bare pipeline touches no FP state of its
 * own (save/restore is a no-op, see latx/compat/fenv.h), so the struct only
 * has to exist and be cheap to embed in CPUX86State.
 */
typedef struct float_status {
    uint8_t float_rounding_mode;
    uint8_t float_exception_flags;
    uint8_t flush_to_zero;
    uint8_t flush_inputs_to_zero;
    uint8_t default_nan_mode;
    uint8_t snan_bit_is_one;
} float_status;

#endif /* SOFTFLOAT_TYPES_H */
