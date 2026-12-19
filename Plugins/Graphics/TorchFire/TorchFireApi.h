#pragma once

#ifdef TORCHFIRE_EXPORTS
#define TORCHFIRE_API extern "C" __declspec(dllexport)
#else
#define TORCHFIRE_API extern "C" __declspec(dllimport)
#endif

// The map torches' flames as TorchFire draws them: each one's base (world, y down), on its brazier or cup when one
// stands under it (Holders.cpp), else where the map puts the torch. Known once the map's models are loaded; until then,
// and on a map without torches, none.
// Fills at most `capacity` places (x, y, z each) into `out` and returns how many flames the map has. `serial` (may be
// null) gets a number that changes whenever the list does (a new map, its holders found): read again when it changes.
// Any thread.
TORCHFIRE_API unsigned TorchFire_Flames(float* out, unsigned capacity, unsigned* serial);
