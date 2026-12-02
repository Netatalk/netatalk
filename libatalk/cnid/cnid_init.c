/*
 * Copyright (C) 2003 the Netatalk Team
 * Copyright (C) 2003 Rafal Lewczuk <rlewczuk@pronet.pl>
 *
 * This program is free software; you can redistribute and/or modify
 * it under the terms of the GNU General Public License as published
 * by the Free Software Foundation version 2 of the License or later
 * version if explicitly stated by any of above copyright holders.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 *
 * 2024/07/05: Rafal Lewczuk gave permission to change the license
 * to a later verion of the GNU GPL in
 * https://github.com/Netatalk/netatalk/issues/1193
 *
 */

/*!
 * @file
 * @brief initialization stuff for CNID backends.
 *
 * Currently it only employs static bindings.
 * No plans for dynamically loaded CNID backends here (temporary).
 * Maybe somewhere in the future.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <stdlib.h>

#include <atalk/cnid.h>
#include <atalk/logger.h>

#ifdef CNID_BACKEND_MYSQL
extern struct _cnid_module cnid_mysql_module;
#endif

extern struct _cnid_module cnid_sqlite_module;

/*!
 * @brief Register the CNID backends built into the server
 *
 * The sqlite backend always registers, and MySQL does in a build with
 * CNID_BACKEND_MYSQL.
 */
void cnid_init(void)
{
#ifdef CNID_BACKEND_MYSQL
    cnid_register(&cnid_mysql_module);
#endif
    cnid_register(&cnid_sqlite_module);
}
