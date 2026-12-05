extern void dyn_init_log_append(int id);

int plugin_mul(int a, int b) {
    return a * b;
}

__attribute__((constructor))
static void dyn_plugin_ctor(void) {
    dyn_init_log_append(4);
}

__attribute__((destructor))
static void dyn_plugin_dtor(void) {
    dyn_init_log_append(5);
}
