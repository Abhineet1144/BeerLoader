/* Beer OpenGL (BGL): diagnostics. */
#pragma once

/* Logs the first call of a GL function the translator does not implement yet (BEER_GL_LOG=0 silences it). */
void bgl_unimplemented(const char *name);
