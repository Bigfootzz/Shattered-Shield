Caustic textures caust00.png .. caust31.png (256x256, grayscale RGB)

Generated procedurally for Shattered Shield on 2026-12-28. These are our
own generation, not third-party assets: two layers of tileable (toroidal)
Voronoi cells with bright filaments where F2-F1 is small, a periodic domain
warp to curve the filaments, and seed points orbiting with integer cycle
counts over the 32-frame loop. Every frame therefore tiles seamlessly in
x/y and frame 31 flows back into frame 0. Generator seed 20261228
(NumPy default_rng); primary layer 8x8 cells, secondary 13x13, bright
filaments (~1.0) on mid-dark cell interiors (~0.28), matching the loader's
<grey><mad:-0.6,0.6> mapping and the ONE_MINUS_SRC_COLOR caustics blend in
src/engine/renderva.cpp.

License: use and distribute freely with Shattered Shield; no attribution
required. (The previous readme in this folder credited the original
upstream caustic program, whose textures were never present in this repo;
these replacement textures contain none of that material.)
