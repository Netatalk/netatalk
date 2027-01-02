/*
 * Copyright (C) 2027 Andy Lemin (andylemin)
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
 * @brief crypt() for the tests that build in a passwd UAM and check no
 *        password, as not every system has one
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

char *crypt(const char *phrase, const char *setting);

/*! @brief Match no password */
char *crypt(const char *phrase _U_, const char *setting _U_)
{
    return "*";
}
