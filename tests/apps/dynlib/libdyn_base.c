static int g_init_log[8];
static int g_init_count;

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
