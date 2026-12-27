/* Every shim table the import binder searches (loader.c find_shim), and imported variables. */
#include "host.h"

extern const ShimEnt shims_coro[], shims_dinput[], shims_net[], shims_steam[], shims_openvr[], shims_extra[], shims_vulkan[];
extern const ShimEnt shims_win_file[], shims_win_sys[], shims_win_gdi[], shims_win_mm[], shims_win_adv[];   /* Windows API shims */
const ShimEnt *const g_shim_tables[] = {
    shims_openvr, shims_extra, shims_vulkan, shims_coro,
    shims_steam,   /* first: replaces the old Family Guy STEAM_API entries in shims_misc */
    shims_kernel, shims_win_file, shims_win_sys, shims_win_gdi, shims_win_mm, shims_win_adv, shims_user, shims_misc, shims_dinput, shims_net, shims_crt, 0
};

/* Imported data (not functions). Valve's DLLs link their CRT statically and the mod's CRT is the
 * translated ucrtbase/vcruntime140/msvcp140, whose data exports bind like functions (to their
 * own addresses). Only an MSVCR* import would need host storage. */
uint32_t crt_data_import_dll(const char *dll, const char *name) {
    if (!strncasecmp(dll, "MSVCR", 5)) return crt_data_import(name);
    return 0;
}
