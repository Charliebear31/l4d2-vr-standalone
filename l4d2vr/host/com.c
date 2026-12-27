/* COM classes the host provides to CoCreateInstance. None yet: everything is "not registered",
 * which Source handles (it only asks for optional things). Audio goes through Miles -> DirectSound
 * (DirectSoundCreate8 export, not COM), see shims_dsound later. */
#include "host.h"

uint32_t com_create(Cpu *c, const char *clsid, const char *iid) { (void)c; (void)clsid; (void)iid; return 0; }

/* the frame counter the debug tools key on (watchdog, input scripts): counted at Present */
volatile unsigned long long g_frames;

/* fgm's rt.c starts its table list with the exe's table "gen_table"; here every module,
 * the exe included, is added with rt_add_table, so this one is empty */
const FnEnt gen_table[1];
const unsigned gen_count = 0;
