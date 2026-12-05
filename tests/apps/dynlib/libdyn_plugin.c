extern void dyn_init_log_append(int id);

__thread int plugin_tls_val = 77;

int plugin_mul(int a, int b) {
    return a * b;
}

int plugin_tls_bump(int delta) {
    plugin_tls_val += delta;
    return plugin_tls_val;
}

int plugin_local_only(void) {
    return 31337;
}

__attribute__((constructor))
static void dyn_plugin_ctor(void) {
    dyn_init_log_append(4);
}

__attribute__((destructor))
static void dyn_plugin_dtor(void) {
    dyn_init_log_append(5);
}
