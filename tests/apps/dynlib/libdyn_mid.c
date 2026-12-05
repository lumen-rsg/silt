extern int dyn_base_value(void);
extern void dyn_init_log_append(int id);

__attribute__((weak)) int dyn_override_me(void) {
    return 10;
}

int dyn_mid_compute(void) {
    return dyn_base_value() + 1;
}

int dyn_call_override(void) {
    return dyn_override_me();
}

__attribute__((constructor))
static void dyn_mid_ctor(void) {
    dyn_init_log_append(2);
}
