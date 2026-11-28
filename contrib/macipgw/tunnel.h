/*
 * Copyright (C) 1997 Stefan Bethke. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

/*!
 * @file
 * @brief IP tunnel lifecycle and packet I/O interface for the MacIP gateway
 */

#include <stdint.h>

extern int  tunnel_open(uint32_t net, uint32_t mask, outputfunc_t o);
extern void tunnel_close(void);
extern void tunnel_input(void);
extern void tunnel_output(char *buffer, int len);
