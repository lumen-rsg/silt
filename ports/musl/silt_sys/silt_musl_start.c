#include <stdint.h>
#include <stdlib.h>

extern void __silt_musl_init_runtime(int argc, char* argv[],
                                     uintptr_t exec_info_addr,
                                     char*** envp_out);
extern int main(int argc, char* argv[], char* envp[]);

__attribute__((noreturn))
void silt_musl_start(int argc, char* argv[], uintptr_t exec_info_addr) {
    char** envp = NULL;
    __silt_musl_init_runtime(argc, argv, exec_info_addr, &envp);
    exit(main(argc, argv, envp));
}
