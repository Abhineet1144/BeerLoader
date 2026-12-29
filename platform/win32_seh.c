#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "win32_seh.h"

#include <stddef.h>
#include <stdio.h>
#include <sys/uio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#define CONTEXT_RSP_OFFSET 0x98u
#define CONTEXT_RIP_OFFSET 0xf8u
#define CONTEXT_AMD64_SIZE 0x4d0u
#define UNW_FLAG_EHANDLER 1u

static uint64_t context_u64(const void *context, size_t offset)
{
    uint64_t value;
    memcpy(&value, (const uint8_t *)context + offset, sizeof(value));
    return value;
}

static void context_put_u64(void *context, size_t offset, uint64_t value)
{
    memcpy((uint8_t *)context + offset, &value, sizeof(value));
}

static int stack_contains(uint64_t low, uint64_t high, uint64_t address,
                          uint64_t size)
{
    return low && high > low && address >= low && size <= high - address;
}

static BeerSehHandlerCaller g_handler_caller;
static BeerSehBoundaryResolver g_boundary_resolver;

void beer_seh_set_boundary_resolver(BeerSehBoundaryResolver resolver)
{
    g_boundary_resolver = resolver;
}

void beer_seh_set_handler_caller(BeerSehHandlerCaller caller)
{
    g_handler_caller = caller;
}

/* BEER_CXX_FRAME_REGS=1: for an MSVC C++ throw, the nonvolatile registers of each frame and the data they point at.
 * Reads go through the kernel, so a stale pointer only leaves a gap. */
static void seh_trace_frame_registers(uint32_t frame, const uint8_t *context)
{
    static const struct { const char *name; uint32_t offset; } registers[] = {
        {"rbx", 0x90}, {"rbp", 0xa0}, {"rsi", 0xa8}, {"rdi", 0xb0},
        {"r12", 0xd8}, {"r13", 0xe0}, {"r14", 0xe8}, {"r15", 0xf0}, {"rsp", 0x98} };
    fprintf(stderr, "[CXXREG] frame %u pc=0x%llx\n", frame,
            (unsigned long long)context_u64(context, CONTEXT_RIP_OFFSET));
    for (size_t i = 0; i < sizeof(registers) / sizeof(*registers); ++i) {
        const uint64_t value = context_u64(context, registers[i].offset);
        uint64_t words[24];
        const size_t count = registers[i].offset == 0x98 ? 24 : 8;
        struct iovec local = {words, count * 8}, remote = {(void *)(uintptr_t)value, count * 8};
        fprintf(stderr, "[CXXREG]   %s=%llx", registers[i].name, (unsigned long long)value);
        if (value > 0xffff && process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)(count * 8)) {
            fprintf(stderr, " ->");
            for (size_t word = 0; word < count; ++word) fprintf(stderr, " %llx", (unsigned long long)words[word]);
        }
        fputc('\n', stderr);
    }
}

int beer_seh_dispatch(BeerExceptionRecord64 *record, void *context_record,
                      BeerSehLookupFunction lookup,
                      BeerSehAddressValidator executable_address,
                      void *opaque, uint64_t stack_low, uint64_t stack_high,
                      uint32_t max_frames, uint32_t *visited_frames)
{
    if (visited_frames) *visited_frames = 0;
    if (!record || !context_record || !lookup || !max_frames ||
        stack_high <= stack_low)
        return 0;
    /* A noncontinuable exception (every C++ throw is raised that way) is still dispatched down the frames:
     * its handlers unwind to a catch block. Only a handler asking to CONTINUE EXECUTION is illegal. */

    uint8_t walk_context[CONTEXT_AMD64_SIZE] __attribute__((aligned(16)));
    memcpy(walk_context, context_record, sizeof(walk_context));
    const int trace_registers = record->code == 0xe06d7363u && getenv("BEER_CXX_FRAME_REGS") != NULL;

    for (uint32_t frame_index = 0; frame_index < max_frames; ++frame_index) {
        uint64_t control_pc = context_u64(walk_context, CONTEXT_RIP_OFFSET);
        uint64_t old_rsp = context_u64(walk_context, CONTEXT_RSP_OFFSET);
        if (!control_pc || !stack_contains(stack_low, stack_high, old_rsp, 8))
            return 0;

        if (trace_registers && frame_index < 12) seh_trace_frame_registers(frame_index, walk_context);
        uint64_t image_base = 0;
        const BeerRuntimeFunction *entry = lookup(control_pc, &image_base, opaque);
        if (!entry && getenv("BEER_EXCEPTION_DIAGNOSTICS"))
            fprintf(stderr, "[SEH] frame %u pc=0x%llx: no runtime function entry\n", frame_index,
                    (unsigned long long)control_pc);
        if (!entry && g_boundary_resolver && g_boundary_resolver(control_pc, walk_context)) {
            if (visited_frames) *visited_frames = frame_index + 1;
            continue;
        }
        if (!entry) {
            uint64_t caller;
            memcpy(&caller, (const void *)(uintptr_t)old_rsp, sizeof(caller));
            if (!caller || (executable_address &&
                            !executable_address(caller, opaque)))
                return 0;
            context_put_u64(walk_context, CONTEXT_RSP_OFFSET, old_rsp + 8);
            context_put_u64(walk_context, CONTEXT_RIP_OFFSET, caller);
            if (visited_frames) *visited_frames = frame_index + 1;
            continue;
        }

        uint64_t handler_data = 0;
        uint64_t establisher_frame = 0;
        int unwind_ok = 0;
        uint64_t handler = beer_virtual_unwind(UNW_FLAG_EHANDLER, image_base,
                                                control_pc, entry, walk_context,
                                                &handler_data,
                                                &establisher_frame, &unwind_ok);
        uint64_t new_rsp = context_u64(walk_context, CONTEXT_RSP_OFFSET);
        if (getenv("BEER_EXCEPTION_DIAGNOSTICS"))
            fprintf(stderr, "[SEH] frame %u pc=0x%llx image=0x%llx entry=%p unwind_ok=%d rsp=0x%llx -> 0x%llx "
                    "establisher=0x%llx handler=0x%llx\n", frame_index, (unsigned long long)control_pc,
                    (unsigned long long)image_base, (const void *)entry, unwind_ok, (unsigned long long)old_rsp,
                    (unsigned long long)new_rsp, (unsigned long long)establisher_frame, (unsigned long long)handler);
        if (!unwind_ok || new_rsp <= old_rsp || new_rsp > stack_high ||
            establisher_frame < stack_low || establisher_frame >= stack_high)
            return 0;
        if (visited_frames) *visited_frames = frame_index + 1;

        if (handler) {
            if (executable_address && !executable_address(handler, opaque))
                return 0;
            BeerDispatcherContext64 dispatcher;
            memset(&dispatcher, 0, sizeof(dispatcher));
            dispatcher.control_pc = control_pc;
            dispatcher.image_base = image_base;
            dispatcher.function_entry = entry;
            dispatcher.establisher_frame = establisher_frame;
            dispatcher.context_record = walk_context;
            dispatcher.language_handler = handler;
            dispatcher.handler_data = handler_data;
            dispatcher.scope_index = 0;

            if (getenv("BEER_EXCEPTION_DIAGNOSTICS"))
                fprintf(stderr, "[SEH] calling handler 0x%llx for frame %u pc=0x%llx establisher=0x%llx\n",
                        (unsigned long long)handler, frame_index,
                        (unsigned long long)control_pc,
                        (unsigned long long)establisher_frame);
            int32_t disposition = g_handler_caller ?
                g_handler_caller(handler, record, establisher_frame, context_record, &dispatcher,
                                 context_u64(context_record, CONTEXT_RSP_OFFSET)) :
                ((BeerLanguageHandler)(uintptr_t)handler)(record, establisher_frame, context_record, &dispatcher);
            if (getenv("BEER_EXCEPTION_DIAGNOSTICS"))
                fprintf(stderr, "[SEH] handler 0x%llx returned disposition %d\n",
                        (unsigned long long)handler, disposition);
            if (disposition == BEER_EXCEPTION_DISPOSITION_CONTINUE_EXECUTION)
                return (record->flags & BEER_EXCEPTION_NONCONTINUABLE) ? 0 : 1;
            if (disposition != BEER_EXCEPTION_DISPOSITION_CONTINUE_SEARCH)
                return 0;
        }
    }
    return 0;
}
