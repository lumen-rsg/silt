#include "runtime.h"
#include "silt_arch_probes.h"

int main(void) {
    return silt_arch_fp_state_is_zero() ? 0 : 125;
}
