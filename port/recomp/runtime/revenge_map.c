#ifdef ZUMA_REVENGE
// Keeps clouds off zones the player has reached (issue #7). Called while the map
// screen is set up (0x4f95d0), when eax holds the number of zones cleared in the
// save. That number can lag behind the zone the player is in, and the map covers
// every zone beyond it. Being in zone N means the zones before it are cleared.
//
// The map between zones (first argument set) lifts its own clouds, so it is left
// alone. Only the map is affected; the save is not changed.
#include "recomp_runtime.h"

void revenge_clear_reached_zones(Cpu *cpu) {
    int32_t cleared = (int32_t)cpu->eax;
    int32_t zone = (int32_t)recomp_read32(cpu->ebp + 0xc);
    if (recomp_read8(cpu->ebp + 8) || zone < 2 || zone > 6) return;
    if (cleared >= 0 && cleared < zone - 1) cpu->eax = (uint32_t)(zone - 1);
}
#endif
