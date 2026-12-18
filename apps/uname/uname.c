#include "runtime.h"

int main(int argc, char* argv[]) {
    int all = argc > 1 && strcmp(argv[1], "-a") == 0;
    neva_print("Silt");
#ifdef __mips__
    if (all) neva_print(" neva 0.1.0 mips32");
#else
    if (all) neva_print(" neva 0.1.0 aarch64");
#endif
    neva_println("");
    return 0;
}
