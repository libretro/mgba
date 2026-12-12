/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef LIBRETRO_GL_H
#define LIBRETRO_GL_H

#include "libretro.h"

struct mCore;

void LibretroGLLoad(struct mCore*, retro_environment_t, retro_log_printf_t);
void LibretroGLUnload(void);
unsigned LibretroGLMaxScale(void);
bool LibretroGLUpdateOptionsDisplay(retro_environment_t, bool force);
void LibretroGLUpdateScale(retro_environment_t);
bool LibretroGLPrepare(retro_environment_t, bool skipFrame);
bool LibretroGLPresent(unsigned width, unsigned height);

#endif
