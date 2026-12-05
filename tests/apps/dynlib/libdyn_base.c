static int g_init_log[8];
static int g_init_count;

__thread int dyn_tls_init = 1234;
__thread int dyn_tls_bss;

int dyn_tls_get_init(void) {
    return dyn_tls_init;
}

void dyn_tls_set_init(int v) {
    dyn_tls_init = v;
}

int dyn_tls_get_bss(void) {
    return dyn_tls_bss;
}

void dyn_tls_set_bss(int v) {
    dyn_tls_bss = v;
}

int dyn_base_value(void) {
    return 41;
}

void dyn_init_log_append(int id) {
    if (g_init_count < 8) g_init_log[g_init_count++] = id;
}

int dyn_init_log_get(int index) {
    if (index < 0 || index >= g_init_count) return -1;
    return g_init_log[index];
}

int dyn_init_log_len(void) {
    return g_init_count;
}

int (*const dyn_relro_fn)(void) = dyn_base_value;

__attribute__((constructor))
static void dyn_base_ctor(void) {
    dyn_init_log_append(1);
}
