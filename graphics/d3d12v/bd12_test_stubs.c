/* Loader-only symbols for the standalone bd12 tests (make test-d3d12v, test-bd12-rt), which link the loader's
 * object files without loader.o. */
#include <stdint.h>
int beer_guest_module_info(int index, uint64_t *base, uint64_t *size, const char **name)
{
    (void)index; (void)base; (void)size; (void)name;
    return 0;
}
void beer_control_inject_key(unsigned vk, unsigned dik, int extended, int down)
{
    (void)vk; (void)dik; (void)extended; (void)down;
}
void beer_pin_render_thread(void) {}
int (*g_beer_lazy_fault_hook)(void *addr);
__thread uint64_t g_host_call_stack_base, g_host_call_stack_top;
__thread uint64_t g_dispatch_incoming_rsp, g_dispatch_incoming_return;
