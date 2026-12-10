// Effekseer particle effects, Flamestrike proof (Dec 8, 2026).
//
// Plain-C interface on purpose: no Effekseer header is included here, so no
// Effekseer type leaks into the engine. Only effekseer_hook.cpp includes
// Effekseer and needs C++17. The engine calls these from rendergl.cpp
// (per-frame draw) and fpsgame/client.cpp (Flamestrike triggers).
#pragma once

// Create the Effekseer manager + GL renderer. Safe to call repeatedly
// (no-op after the first success). No-ops and stays unavailable when the
// GL version is below 3.2, so the game keeps working without effects.
void effekseer_init();

// Release the manager + renderer. Safe to call when never initialized.
void effekseer_shutdown();

// True once init succeeded and effects can play.
bool effekseer_available();

// Per-frame update + draw. Call immediately after renderparticles(true) in
// the main pass only (gl_drawframe_real). Returns early while reflecting
// or refracting, and lazily initializes on first call. fovy is in degrees,
// aspect is w/h, farplane is the engine far plane (worldsize*2).
void effekseer_render_frame(float fovy, float aspect, int farplane);

// Load the effect at the game-relative path (cached by path) and play it
// at (x, y, z) in Cube world coordinates, with the up-axis fix applied
// (see effekseer_hook.cpp). Returns the Effekseer handle, or -1 when the
// effect cannot be loaded/played. The handle is an int on purpose so
// client.cpp never needs an Effekseer type.
int effekseer_play_zup(const char *path, float x, float y, float z);

// Stop one playing effect. No-op for -1 or an already-finished handle.
void effekseer_stop(int handle);

// True while the effect instance still exists (playing). False for -1,
// an unknown handle, or a finished effect. The manager garbage-collects
// finished instances on Update, so this goes false at the effect's
// natural end. Used by the client to park a one-shot burst handle at
// AOEEND and stop it once it has finished (Flamestrike proof, Dec 8).
bool effekseer_is_playing(int handle);
