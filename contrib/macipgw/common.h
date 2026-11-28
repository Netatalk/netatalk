/*
 * Copyright (C) 1997 Stefan Bethke. All rights reserved.
 * Copyright (C) 2025 Daniel Markstedt <daniel@mindani.net>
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
 * @brief MacIP gateway configuration and packet output callback types
 */

typedef void (*outputfunc_t)(char *buffer, int len);

typedef struct {
    char *network;
    char *netmask;
    char *nameserver;
    char *zone;
    char *unprivileged_user;
} macip_options;

macip_options *read_options(const char *);
