// FILE: kernel/mm/ubsan.c
// Minimal UndefinedBehaviorSanitizer runtime for the vOS kernel.
// Compiled without -fsanitize=undefined or -fstack-protector-strong.

#include "kernel.h"
#include "sanitizer.h"

#ifdef CONFIG_UBSAN

struct ubsan_source_location {
    const char *filename;
    uint32_t line;
    uint32_t column;
};

struct ubsan_type_descriptor {
    uint16_t type_kind;
    uint16_t type_info;
    char type_name[1];
};

struct ubsan_overflow_data {
    struct ubsan_source_location loc;
    struct ubsan_type_descriptor *type;
};

struct ubsan_shift_oob_data {
    struct ubsan_source_location loc;
    struct ubsan_type_descriptor *lhs_type;
    struct ubsan_type_descriptor *rhs_type;
};

struct ubsan_oob_data {
    struct ubsan_source_location loc;
    struct ubsan_type_descriptor *array_type;
    struct ubsan_type_descriptor *index_type;
};

struct ubsan_type_mismatch_data_v1 {
    struct ubsan_source_location loc;
    struct ubsan_type_descriptor *type;
    uint8_t log_alignment;
    uint8_t type_check_kind;
};

struct ubsan_type_mismatch_data {
    struct ubsan_source_location loc;
    struct ubsan_type_descriptor *type;
    uintptr_t alignment;
    uint8_t type_check_kind;
};

struct ubsan_nonnull_arg_data {
    struct ubsan_source_location loc;
    struct ubsan_source_location attr_loc;
    int arg_index;
};

struct ubsan_nonnull_return_data {
    struct ubsan_source_location attr_loc;
};

struct ubsan_invalid_value_data {
    struct ubsan_source_location loc;
    struct ubsan_type_descriptor *type;
};

struct ubsan_invalid_builtin_data {
    struct ubsan_source_location loc;
    uint8_t kind;
};

struct ubsan_pointer_overflow_data {
    struct ubsan_source_location loc;
};

struct ubsan_vla_bound_data {
    struct ubsan_source_location loc;
    struct ubsan_type_descriptor *type;
};

struct ubsan_implicit_conversion_data {
    struct ubsan_source_location loc;
    struct ubsan_type_descriptor *from_type;
    struct ubsan_type_descriptor *to_type;
    uint8_t kind;
};

struct ubsan_alignment_assumption_data {
    struct ubsan_source_location loc;
    struct ubsan_source_location assumption_loc;
    struct ubsan_type_descriptor *type;
};

struct ubsan_unreachable_data {
    struct ubsan_source_location loc;
};

static volatile uint64_t ubsan_reports = 0;
static volatile bool ubsan_test_active = false;
static volatile uint64_t ubsan_test_hits = 0;

bool ubsan_is_enabled(void)
{
    return true;
}

uint64_t ubsan_report_count(void)
{
    return __atomic_load_n(&ubsan_reports, __ATOMIC_RELAXED);
}

void ubsan_test_begin(void)
{
    __atomic_store_n(&ubsan_test_hits, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ubsan_test_active, true, __ATOMIC_RELEASE);
}

uint64_t ubsan_test_end(void)
{
    __atomic_store_n(&ubsan_test_active, false, __ATOMIC_RELEASE);
    return __atomic_load_n(&ubsan_test_hits, __ATOMIC_ACQUIRE);
}

static void ubsan_report(const char *kind, const struct ubsan_source_location *loc,
                         uintptr_t val1, uintptr_t val2)
{
    __atomic_add_fetch(&ubsan_reports, 1, __ATOMIC_RELAXED);
    const char *file = (loc && loc->filename) ? loc->filename : "?";
    uint32_t line = loc ? loc->line : 0;
    uint32_t col = loc ? loc->column : 0;

    printf("[UBSAN] %s at %s:%u:%u (v1=%lx v2=%lx)\n",
           kind, file, line, col, (unsigned long)val1, (unsigned long)val2);

    if (__atomic_load_n(&ubsan_test_active, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&ubsan_test_hits, 1, __ATOMIC_RELAXED);
        return;
    }

    PANIC("UBSAN: %s at %s:%u:%u", kind, file, line, col);
}

void __ubsan_handle_add_overflow(struct ubsan_overflow_data *data, uintptr_t lhs, uintptr_t rhs)
{
    ubsan_report("add-overflow", &data->loc, lhs, rhs);
}

void __ubsan_handle_sub_overflow(struct ubsan_overflow_data *data, uintptr_t lhs, uintptr_t rhs)
{
    ubsan_report("sub-overflow", &data->loc, lhs, rhs);
}

void __ubsan_handle_mul_overflow(struct ubsan_overflow_data *data, uintptr_t lhs, uintptr_t rhs)
{
    ubsan_report("mul-overflow", &data->loc, lhs, rhs);
}

void __ubsan_handle_negate_overflow(struct ubsan_overflow_data *data, uintptr_t old_val)
{
    ubsan_report("negate-overflow", &data->loc, old_val, 0);
}

void __ubsan_handle_divrem_overflow(struct ubsan_overflow_data *data, uintptr_t lhs, uintptr_t rhs)
{
    ubsan_report("divrem-overflow", &data->loc, lhs, rhs);
}

void __ubsan_handle_shift_out_of_bounds(struct ubsan_shift_oob_data *data, uintptr_t lhs, uintptr_t rhs)
{
    ubsan_report("shift-out-of-bounds", &data->loc, lhs, rhs);
}

void __ubsan_handle_out_of_bounds(struct ubsan_oob_data *data, uintptr_t idx)
{
    ubsan_report("out-of-bounds", &data->loc, idx, 0);
}

void __ubsan_handle_type_mismatch_v1(struct ubsan_type_mismatch_data_v1 *data, uintptr_t ptr)
{
    uintptr_t align = 1UL << data->log_alignment;
    if (ptr == 0) {
        ubsan_report("null-pointer-deref", &data->loc, ptr, align);
    } else if (align > 1 && (ptr & (align - 1)) != 0) {
        ubsan_report("misaligned-access", &data->loc, ptr, align);
    } else {
        ubsan_report("type-mismatch", &data->loc, ptr, align);
    }
}

void __ubsan_handle_type_mismatch(struct ubsan_type_mismatch_data *data, uintptr_t ptr)
{
    ubsan_report("type-mismatch", &data->loc, ptr, data->alignment);
}

void __ubsan_handle_nonnull_arg(struct ubsan_nonnull_arg_data *data)
{
    ubsan_report("nonnull-arg", &data->loc, (uintptr_t)data->arg_index, 0);
}

void __ubsan_handle_nonnull_return_v1(struct ubsan_nonnull_return_data *data,
                                      struct ubsan_source_location *loc)
{
    (void)data;
    ubsan_report("nonnull-return", loc, 0, 0);
}

void __ubsan_handle_load_invalid_value(struct ubsan_invalid_value_data *data, uintptr_t val)
{
    ubsan_report("load-invalid-value", &data->loc, val, 0);
}

void __ubsan_handle_invalid_builtin(struct ubsan_invalid_builtin_data *data)
{
    ubsan_report("invalid-builtin", &data->loc, data->kind, 0);
}

void __ubsan_handle_pointer_overflow(struct ubsan_pointer_overflow_data *data,
                                     uintptr_t base, uintptr_t result)
{
    ubsan_report("pointer-overflow", &data->loc, base, result);
}

void __ubsan_handle_vla_bound_not_positive(struct ubsan_vla_bound_data *data, uintptr_t bound)
{
    ubsan_report("vla-bound-not-positive", &data->loc, bound, 0);
}

void __ubsan_handle_implicit_conversion(struct ubsan_implicit_conversion_data *data,
                                        uintptr_t src, uintptr_t dst)
{
    ubsan_report("implicit-conversion", &data->loc, src, dst);
}

void __ubsan_handle_alignment_assumption(struct ubsan_alignment_assumption_data *data,
                                         uintptr_t ptr, uintptr_t alignment, uintptr_t offset)
{
    (void)offset;
    ubsan_report("alignment-assumption", &data->loc, ptr, alignment);
}

void __ubsan_handle_builtin_unreachable(struct ubsan_unreachable_data *data)
{
    ubsan_report("builtin-unreachable", &data->loc, 0, 0);
}

void __ubsan_handle_missing_return(struct ubsan_unreachable_data *data)
{
    ubsan_report("missing-return", &data->loc, 0, 0);
}

#else

bool ubsan_is_enabled(void) { return false; }
uint64_t ubsan_report_count(void) { return 0; }
void ubsan_test_begin(void) {}
uint64_t ubsan_test_end(void) { return 0; }

#endif // CONFIG_UBSAN
