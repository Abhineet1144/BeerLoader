/* The D3D11 unit tests link the swap chain without d3d12_api.c: no guest event is ever signaled there. */
void (*beer_d3d12_get_event_signaler(void))(void) { return 0; }
