/*
 * vecadd: the host program. It fills two vectors, adds them on the GPU and
 * checks the sum.
 *
 *   gpgpu_main([n])   n elements, a multiple of 32; default 4096
 */
#include <stdlib.h>

#include "gpgpu.h"
#include "vecadd_kernels.h"

static int host_a[VECADD_MAX], host_b[VECADD_MAX], host_c[VECADD_MAX];

int gpgpu_main(int argc, char **argv)
{
    unsigned int n = argc > 1 ? (unsigned int)strtoul(argv[1], NULL, 0) : 4096u;

    if (n == 0 || n % GPGPU_BLOCK_SIZE != 0 || n > VECADD_MAX) {
        gpgpu_printf("vecadd: n must be a multiple of %u, at most %u\n", GPGPU_BLOCK_SIZE, VECADD_MAX);
        return 1;
    }

    // Fill the inputs on the host, then copy them to the GPU
    for (unsigned int i = 0; i < n; i++) {
        host_a[i] = (int)i;
        host_b[i] = 1000 * (int)i;
    }
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(vecadd_sym_a, host_a, n * sizeof(int), 0));
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(vecadd_sym_b, host_b, n * sizeof(int), 0));

    // One block of 32 threads for every 32 elements
    GPGPU_CHECK(gpgpu_launch(vecadd, gpgpu_dim3(n / GPGPU_BLOCK_SIZE),
                             gpgpu_symbol_address(vecadd_sym_a),
                             gpgpu_symbol_address(vecadd_sym_b),
                             gpgpu_symbol_address(vecadd_sym_c)));

    // The copy waits for the kernel to finish
    GPGPU_CHECK(gpgpu_memcpy_from_symbol(host_c, vecadd_sym_c, n * sizeof(int), 0));

    unsigned int wrong = 0;
    for (unsigned int i = 0; i < n; i++)
        wrong += host_c[i] != host_a[i] + host_b[i];
    gpgpu_printf("vecadd: %u of %u elements wrong\n%s\n", wrong, n, wrong ? "FAIL" : "PASS");
    return wrong ? 1 : 0;
}
