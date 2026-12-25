#ifndef BEER_WIN32_UNWIND_H
#define BEER_WIN32_UNWIND_H

#include <stdint.h>

typedef struct BeerRuntimeFunction {
    uint32_t begin_address;
    uint32_t end_address;
    uint32_t unwind_data;
} BeerRuntimeFunction;

#if defined(__x86_64__)
typedef const BeerRuntimeFunction *(__attribute__((ms_abi)) *BeerFunctionTableCallback)(
    uint64_t control_pc, void *context);
#else
typedef const BeerRuntimeFunction *(*BeerFunctionTableCallback)(uint64_t control_pc,
                                                                 void *context);
#endif

/* Register runtime function metadata generated after image loading. These mirror
 * the Win64 RtlAdd/Delete/InstallFunctionTable APIs. The caller owns table and
 * callback storage until it unregisters the entry. */
int beer_add_function_table(const BeerRuntimeFunction *table, uint32_t count,
                            uint64_t base_address);
int beer_delete_function_table(const BeerRuntimeFunction *table);
int beer_install_function_table_callback(uint64_t table_identifier,
                                         uint64_t base_address,
                                         uint32_t length,
                                         BeerFunctionTableCallback callback,
                                         void *context);
const BeerRuntimeFunction *beer_lookup_dynamic_function_entry(uint64_t control_pc,
                                                               uint64_t *image_base);
void beer_reset_dynamic_function_tables(void);
/* True when address lies in a range registered with RtlAddFunctionTable (base to the furthest entry end) or
 * RtlInstallFunctionTableCallback (base, length): code the process generated and described for unwinding. */
int beer_dynamic_function_table_covers(uint64_t address);
void *beer_add_growable_function_table(const BeerRuntimeFunction *table, uint32_t count, uint32_t maximum,
                                       uint64_t range_base, uint64_t range_end);
void beer_grow_function_table(void *handle, uint32_t count);
void beer_delete_growable_function_table(void *handle);

/* Applies one AMD64 UNWIND_INFO record to a Windows CONTEXT. Returns the
 * language-specific exception handler, or zero when none is present. Invalid
 * or unsupported metadata leaves the context unchanged and sets *ok to zero. */
int beer_unwind_stack_plausible(uint64_t address);
uint64_t beer_virtual_unwind(uint32_t handler_type, uint64_t image_base,
                            uint64_t control_pc,
                            const BeerRuntimeFunction *function_entry,
                            void *context_record, uint64_t *handler_data,
                            uint64_t *establisher_frame, int *ok);

/* AMD64 KNONVOLATILE_CONTEXT_POINTERS: 16 XMM slots, then 16 integer slots,
 * both indexed by the register numbers in the unwind codes. */
typedef struct {
    uint64_t floating[16];
    uint64_t integer[16];
} BeerNonvolatileContextPointers;

uint64_t beer_virtual_unwind_with_locations(uint32_t handler_type, uint64_t image_base,
                            uint64_t control_pc, const BeerRuntimeFunction *function_entry,
                            void *context_record, uint64_t *handler_data,
                            uint64_t *establisher_frame,
                            BeerNonvolatileContextPointers *locations, int *ok);

#endif
