#ifndef READYUP_PRECACHE_IFACE_H
#define READYUP_PRECACHE_IFACE_H
/*
 * readyup.precache.v1: resources every map load should precache, from any plugin. The addons plugin
 * owns the map's resource-manifest hook and provides this; other plugins hand it paths so clients
 * load those models with the map instead of mid-round (a knife a player swaps to, a bot's knife:
 * a model loaded mid-round can stall a client past CS2's snapshot history, and the full update
 * after it crashes clients, 2026-12-03). Get it with
 *
 *   auto* p = (const ru_precache_v1*)api->get_interface(api->self, RU_PRECACHE_IFACE_NAME, 1);
 *
 * Paths apply from the next map load on (the addons plugin reloads the first map once for its own
 * reasons, so a plugin that adds them at load is in time for it). Same ABI rules as plugin_api.h:
 * plain C, members only appended, struct_size first. Game thread.
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RU_PRECACHE_IFACE_NAME "readyup.precache.v1"
#define RU_PRECACHE_IFACE_VERSION 1u

typedef struct ru_precache_v1 {
  uint32_t struct_size; /* sizeof(ru_precache_v1) of the provider */
  /* Adds a resource path ("weapons/models/knife/knife_m9/weapon_knife_m9.vmdl") to every map's
   * manifest. 1 = taken (or already there), 0 = refused (empty or longer than 255 bytes). */
  int (*add)(const char* path);
} ru_precache_v1;

#ifdef __cplusplus
}
#endif

#endif
