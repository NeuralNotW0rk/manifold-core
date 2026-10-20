/* Compiled as C so the build breaks if manifold.h stops being valid C. */
#include "manifold.h"

uint32_t mf_c_abi_check(void)
{
    mf_terrain_params params;
    mf_default_terrain_params(&params);
    (void)params;
    return MF_API_VERSION;
}
