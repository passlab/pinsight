/* The library ml_prog loads while it runs. */
static volatile int calls;
void ml_late_fn(void) { calls++; }
