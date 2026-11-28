/*
 * Copyright (C) 2008,2009 Frank Lahm <franklahm@gmail.com>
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
 * @brief LDAP lookups of UUIDs and names for ACLs
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#ifdef HAVE_LDAP
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#define LDAP_DEPRECATED 1
#include <ldap.h>

#include <atalk/logger.h>
#include <atalk/afp.h>
#include <atalk/uuid.h>
/* For struct ldap_pref */
#include <atalk/ldapconfig.h>
#include <atalk/errchk.h>

typedef enum {
    KEEPALIVE = 1
} ldapcon_t;

/********************************************************
 * LDAP config stuff. Filled by libatalk/acl/ldap_config.c
 ********************************************************/
int ldap_config_valid;

char *ldap_uri;
int  ldap_auth_method;
char *ldap_auth_dn;
char *ldap_auth_pw;
char *ldap_userbase;
int  ldap_userscope;
char *ldap_groupbase;
int  ldap_groupscope;
char *ldap_uuid_attr;
char *ldap_uuid_string;
char *ldap_name_attr;
char *ldap_group_attr;
char *ldap_uid_attr;
char *ldap_userfilter;
char *ldap_groupfilter;
int  ldap_uuid_encoding;

struct ldap_pref ldap_prefs[] = {
    /* pointer to pref,    prefname,              strorint, intfromarray, valid, valid_save */
    {&ldap_uri,            "ldap uri",            0, 0, -1, -1},
    {&ldap_auth_method,    "ldap auth method",    1, 1, -1, -1},
    {&ldap_auth_dn,        "ldap auth dn",        0, 0,  0,  0},
    {&ldap_auth_pw,        "ldap auth pw",        0, 0,  0,  0},
    {&ldap_userbase,       "ldap userbase",       0, 0, -1, -1},
    {&ldap_userscope,      "ldap userscope",      1, 1, -1, -1},
    {&ldap_groupbase,      "ldap groupbase",      0, 0, -1, -1},
    {&ldap_groupscope,     "ldap groupscope",     1, 1, -1, -1},
    {&ldap_uuid_attr,      "ldap uuid attr",      0, 0, -1, -1},
    {&ldap_uuid_string,    "ldap uuid string",    0, 0,  0,  0},
    {&ldap_name_attr,      "ldap name attr",      0, 0, -1, -1},
    {&ldap_group_attr,     "ldap group attr",     0, 0, -1, -1},
    {&ldap_uid_attr,       "ldap uid attr",       0, 0,  0,  0},
    {&ldap_uuid_encoding,  "ldap uuid encoding",  1, 1,  0,  0},
    {&ldap_userfilter,     "ldap user filter",    0, 0,  0,  0},
    {&ldap_groupfilter,    "ldap group filter",   0, 0,  0,  0},
    {&ldap_auth_pw,        "ldap auth pw",        0, 0,  0,  0},
    {NULL,                 NULL,                  0, 0,  0,  0}
};

struct pref_array prefs_array[] = {
    {"ldap auth method", "none",   LDAP_AUTH_NONE},
    {"ldap auth method", "simple", LDAP_AUTH_SIMPLE},
#if 0
    {"ldap auth method", "sasl",   LDAP_AUTH_SASL},
#endif
    {"ldap userscope",   "base",   LDAP_SCOPE_BASE},
    {"ldap userscope",   "one",    LDAP_SCOPE_ONELEVEL},
    {"ldap userscope",   "sub",    LDAP_SCOPE_SUBTREE},
    {"ldap groupscope",  "base",   LDAP_SCOPE_BASE},
    {"ldap groupscope",  "one",    LDAP_SCOPE_ONELEVEL},
    {"ldap groupscope",  "sub",    LDAP_SCOPE_SUBTREE},
    {"ldap uuid encoding", "ms-guid",    LDAP_UUID_ENCODING_MSGUID},
    {"ldap uuid encoding", "string", LDAP_UUID_ENCODING_STRING},
    {NULL,               NULL,     0}
};

/********************************************************
 * Static helper function
 ********************************************************/

/*!
 * @brief LDAP get attribute from filter with base and scope
 *
 * @param searchbase  Base DN for LDAP search
 * @param filter      LDAP search filter
 * @param attributes  Array of attribute names to retrieve
 * @param scope       Search scope (LDAP_SCOPE_BASE, LDAP_SCOPE_ONELEVEL, LDAP_SCOPE_SUBTREE)
 * @param conflags    Connection flags (KEEPALIVE)
 * @param result      unique search result, allocated here, caller must free
 *
 * @returns -1 on error
 * @returns 0 nothing found
 * @returns 1 successful search, result int 'result'
 *
 * All connection managment to the LDAP server is done here. Just set KEEPALIVE if you know
 * you will be dispatching more than one search in a row, then don't set it with the last search.
 * You MUST dispatch the queries timely, otherwise the LDAP handle might timeout.
 */
static int ldap_getattr_fromfilter_withbase_scope(const char *searchbase,
                                                  const char *filter,
                                                  char *attributes[],
                                                  int scope,
                                                  ldapcon_t conflags,
                                                  char **result)
{
    int ret;
    int ldaperr;
    int retrycount = 0;
    int desired_version  = LDAP_VERSION3;
    static int ldapconnected = 0;
    static LDAP *ld     = NULL;
    LDAPMessage *msg    = NULL;
    LDAPMessage *entry  = NULL;
    struct berval **attribute_values = NULL;
    struct timeval timeout;
    LOG(log_maxdebug, logtype_afpd, "ldap: BEGIN");
    timeout.tv_sec = 3;
    timeout.tv_usec = 0;
    /* init LDAP if necessary */
retry:
    ret = 0;

    if (ld == NULL) {
        LOG(log_maxdebug, logtype_default, "ldap: uri: \"%s\"",
            ldap_uri);
        ret = ldap_initialize(&ld, ldap_uri);

        if (ret != LDAP_SUCCESS) {
            LOG(log_error, logtype_default, "ldap: ldap_initialize error: %s (%d)",
                ldap_err2string(ret), ret);
            return -1;
        }

        if (ldap_set_option(ld, LDAP_OPT_PROTOCOL_VERSION, &desired_version) != 0) {
            /* LDAP_OPT_SUCCESS is not in the proposed standard, so we check for 0
               http://tools.ietf.org/id/draft-ietf-ldapext-ldap-c-api-05.txt */
            LOG(log_error, logtype_default, "ldap: ldap_set_option failed!");
            free(ld);
            ld = NULL;
            return -1;
        }
    }

    /* connect */
    if (!ldapconnected) {
        if (LDAP_AUTH_NONE == ldap_auth_method) {
            if (ldap_bind_s(ld, "", "", LDAP_AUTH_SIMPLE) != LDAP_SUCCESS) {
                LOG(log_error, logtype_default, "ldap: ldap_bind failed, auth_method: \'%d\'",
                    ldap_auth_method);
                free(ld);
                ld = NULL;
                return -1;
            }

            ldapconnected = 1;
        } else if (LDAP_AUTH_SIMPLE == ldap_auth_method) {
            if (ldap_bind_s(ld, ldap_auth_dn, ldap_auth_pw,
                            ldap_auth_method) != LDAP_SUCCESS) {
                LOG(log_error, logtype_default,
                    "ldap: ldap_bind failed: ldap_auth_dn: \'%s\', ldap_auth_method: \'%d\'",
                    ldap_auth_dn, ldap_auth_method);
                free(ld);
                ld = NULL;
                return -1;
            }

            ldapconnected = 1;
        }
    }

    LOG(log_maxdebug, logtype_afpd,
        "ldap: start search: base: %s, filter: %s, attr: %s",
        searchbase, filter, attributes[0]);
    /* start LDAP search */
    ldaperr = ldap_search_st(ld, searchbase, scope, filter, attributes, 0, &timeout,
                             &msg);
    LOG(log_maxdebug, logtype_default, "ldap: ldap_search_st returned: %s",
        ldap_err2string(ldaperr));

    if (ldaperr != LDAP_SUCCESS) {
        LOG(log_error, logtype_default,
            "ldap: ldap_search_st failed: %s, retrycount: %i",
            ldap_err2string(ldaperr), retrycount);
        ret = -1;
        goto cleanup;
    }

    /* parse search result */
    LOG(log_maxdebug, logtype_default, "ldap: got %d entries from ldap search",
        ldap_count_entries(ld, msg));

    if ((ret = ldap_count_entries(ld, msg)) != 1) {
        ret = 0;
        goto cleanup;
    }

    entry = ldap_first_entry(ld, msg);

    if (entry == NULL) {
        LOG(log_error, logtype_default, "ldap: ldap_first_entry error");
        ret = -1;
        goto cleanup;
    }

    attribute_values = ldap_get_values_len(ld, entry, attributes[0]);

    if (attribute_values == NULL) {
        LOG(log_error, logtype_default, "ldap: ldap_get_values_len error");
        ret = -1;
        goto cleanup;
    }

    LOG(log_maxdebug, logtype_afpd, "ldap: search result: %s: %s",
        attributes[0], attribute_values[0]->bv_val);
    /* allocate and copy result */
    *result = calloc(1, attribute_values[0]->bv_len + 1);
    memcpy(*result, attribute_values[0]->bv_val, attribute_values[0]->bv_len + 1);

    if (*result == NULL) {
        LOG(log_error, logtype_default, "ldap: memcopy error: %s", strerror(errno));
        ret = -1;
        goto cleanup;
    }

cleanup:

    if (attribute_values) {
        ldap_value_free_len(attribute_values);
    }

    /* FIXME: is there another way to free entry ? */
    while (entry != NULL) {
        entry = ldap_next_entry(ld, entry);
    }

    if (msg) {
        ldap_msgfree(msg);
    }

    if (ldapconnected) {
        if ((ret == -1) || !(conflags & KEEPALIVE)) {
            LOG(log_maxdebug, logtype_default, "ldap: unbind");

            if (ldap_unbind_s(ld) != 0) {
                LOG(log_error, logtype_default, "ldap: unbind: %s\n", ldap_err2string(ldaperr));
                return -1;
            }

            ld = NULL;
            ldapconnected = 0;

            /* In case of error we try twice */
            if (ret == -1) {
                retrycount++;

                if (retrycount < 2) {
                    goto retry;
                }
            }
        }
    }

    return ret;
}

/*!
 * @brief Generate LDAP filter string for UUID query

 * @param[in] uuidstr_in   the UUID as string
 * @param[in] attr_filter  optional attribute
 * @returns   pointer to static filter string
 */
static char *gen_uuid_filter(const char *uuidstr_in, const char *attr_filter)
{
    EC_INIT;
    const char *uuidstr = uuidstr_in;
#define MAX_FILTER_SIZE 512
    static char filter[MAX_FILTER_SIZE];
    char stripped[MAX_FILTER_SIZE];
    /* LDAP Binary Notation is \XX * 16 bytes of UUID + terminator = 49 */
#define LDAP_BIN_UUID_LEN 49
    char ldap_bytes[LDAP_BIN_UUID_LEN];
    memset(stripped, '0', sizeof(stripped));
    stripped[MAX_FILTER_SIZE - 1] = '\0';

    if (ldap_uuid_encoding == LDAP_UUID_ENCODING_MSGUID) {
        /* Convert to LDAP-safe binary encoding for direct query of AD objectGUID attribute */
        int i = 0, s = 0;
        char c;

        while ((c = uuidstr[i])) {
            if ((c >= 'a' && c <= 'f')
                    || (c >= 'A' && c <= 'F')
                    || (c >= '0' && c <= '9')) {
                stripped[s++] = toupper(c);
            }

            i++;
        }

        snprintf(ldap_bytes, LDAP_BIN_UUID_LEN,
                 "\\%c%c\\%c%c\\%c%c\\%c%c\\%c%c\\%c%c\\%c%c\\%c%c"
                 "\\%c%c\\%c%c\\%c%c\\%c%c\\%c%c\\%c%c\\%c%c\\%c%c",
                 /* Data1 (uint32) */
                 stripped[6], stripped[7], stripped[4], stripped[5],
                 stripped[2], stripped[3], stripped[0], stripped[1],
                 /* Data2 (uint16) */
                 stripped[10], stripped[11], stripped[8], stripped[9],
                 /* Data3 (uint16) */
                 stripped[14], stripped[15], stripped[12], stripped[13],
                 /* Data4 (uint64) */
                 stripped[16], stripped[17], stripped[18], stripped[19],
                 stripped[20], stripped[21], stripped[22], stripped[23],
                 stripped[24], stripped[25], stripped[26], stripped[27],
                 stripped[28], stripped[29], stripped[30], stripped[31]);
        uuidstr = ldap_bytes;
    }

    if (attr_filter) {
        snprintf(filter, 256, "(&(%s=%s)(%s))", ldap_uuid_attr, uuidstr, attr_filter);
    } else {
        snprintf(filter, 256, "%s=%s", ldap_uuid_attr, uuidstr);
    }

    if (ret != 0) {
        return NULL;
    }

    return filter;
}

/********************************************************
 * Interface
 ********************************************************/

/*!
 * @brief Escape a string for an LDAP search filter as RFC 4515 requires
 *
 * The characters *, (, ), and backslash become a backslash and 2 hex digits.
 *
 * @param[in]  src     string to escape
 * @param[out] dst     receives the escaped string
 * @param[in]  dstlen  size of dst
 * @returns 0, or -1 when the escaped string and its NUL do not fit in dst
 */
static int ldap_escape_filter_value(const char *src, char *dst, size_t dstlen)
{
    size_t out = 0;

    for (; *src; src++) {
        unsigned char c = (unsigned char) * src;

        if (c == '*' || c == '(' || c == ')' || c == '\\' || c == '\0') {
            if (out + 3 >= dstlen) {
                return -1;
            }

            snprintf(dst + out, dstlen - out, "\\%02x", c);
            out += 3;
        } else {
            if (out + 1 >= dstlen) {
                return -1;
            }

            dst[out++] = (char)c;
        }
    }

    dst[out] = '\0';
    return 0;
}

/*!
 * @brief Search UUID for name in LDAP
 *
 * Caller must free uuid_string when done with it
 *
 * @param[in] name          name to search
 * @param[in] type          type of USER or GROUP
 * @param[out] uuid_string  result as pointer to allocated UUID-string
 *
 * @returns 0 on success, -1 on error or not found
 */
int ldap_getuuidfromname(const char *name, uuidtype_t type, char **uuid_string)
{
    int ret;
    int len;
    char escaped_name[512];
    /* this should really be enough. we don't want to malloc everything! */
    char filter[256];
    char *attributes[] = {ldap_uuid_attr, NULL};
    char *ldap_attr;

    if (!ldap_config_valid) {
        return -1;
    }

    /* make filter */
    if (type == UUID_GROUP) {
        ldap_attr = ldap_group_attr;
    } else {
        /* type hopefully == UUID_USER */
        ldap_attr = ldap_name_attr;
    }

    if (ldap_escape_filter_value(name, escaped_name, sizeof(escaped_name)) != 0) {
        LOG(log_error, logtype_default,
            "ldap_getuuidfromname: name too long to escape");
        return -1;
    }

    len = snprintf(filter, 256, "%s=%s", ldap_attr, escaped_name);

    if (len >= 256 || len == -1) {
        LOG(log_error, logtype_default, "ldap_getuuidfromname: filter error:%d, \"%s\"",
            len, filter);
        return -1;
    }

    if (type == UUID_GROUP) {
        ret = ldap_getattr_fromfilter_withbase_scope(
                  ldap_groupbase,
                  filter,
                  attributes,
                  ldap_groupscope,
                  KEEPALIVE,
                  uuid_string);
    } else  {
        /* type hopefully == UUID_USER */
        ret = ldap_getattr_fromfilter_withbase_scope(
                  ldap_userbase,
                  filter,
                  attributes,
                  ldap_userscope,
                  KEEPALIVE,
                  uuid_string);
    }

    if (ret != 1) {
        return -1;
    }

    if (ldap_uuid_encoding == LDAP_UUID_ENCODING_MSGUID) {
        /* Convert byte array to UUID string (no dashes) */
        unsigned char *uuid_bytes = (unsigned char *) *uuid_string;
        *uuid_string = malloc(37);
        snprintf(*uuid_string, 37,
                 "%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X",
                 uuid_bytes[3], uuid_bytes[2], uuid_bytes[1], uuid_bytes[0], /* Data1 */
                 uuid_bytes[5], uuid_bytes[4], /* Data2 */
                 uuid_bytes[7], uuid_bytes[6], /* Data3 */
                 uuid_bytes[8], uuid_bytes[9], /* Data4 - High Bytes */
                 uuid_bytes[10], uuid_bytes[11], uuid_bytes[12], /* Data4 - Low Bytes */
                 uuid_bytes[13], uuid_bytes[14], uuid_bytes[15]);
        free(uuid_bytes);
        LOG(log_error, logtype_default, "ldap_getuuidfromname: uuid_string: %s",
            *uuid_string);
    }

    return 0;
}

/*!
 * @brief LDAP search wrapper
 *
 * returns allocated storage in name, caller must free it
 *
 * @param[in] uuidstr   uuid to search as ascii string
 * @param[out] name     return pointer to name as allocated string
 * @param[out] type     return type: USER or GROUP
 *
 * @returns 0 on success, -1 on errror or not found
 */
int ldap_getnamefromuuid(const char *uuidstr, char **name, uuidtype_t *type)
{
    EC_INIT;
    char *filter;
    char *attributes[]  = { NULL, NULL};

    if (!ldap_config_valid) {
        EC_FAIL;
    }

    /*
     * Search groups first as group acls are probably used more often.
     * Note the special case of AD where users and groups are stored
     * under the same subtree.
     */
    attributes[0] = ldap_group_attr;
    EC_NULL(filter = gen_uuid_filter(uuidstr, ldap_groupfilter));
    EC_NEG1(ret = ldap_getattr_fromfilter_withbase_scope(
                      ldap_groupbase,
                      filter,
                      attributes,
                      ldap_groupscope,
                      KEEPALIVE,
                      name));

    if (ret == 1) {
        *type = UUID_GROUP;
        EC_EXIT_STATUS(0);
    }

    attributes[0] = ldap_name_attr;
    EC_NULL(filter = gen_uuid_filter(uuidstr, ldap_userfilter));
    EC_NEG1(ret = ldap_getattr_fromfilter_withbase_scope(
                      ldap_userbase,
                      filter,
                      attributes,
                      ldap_userscope,
                      KEEPALIVE,
                      name));

    if (ret == 1) {
        *type = UUID_USER;
        EC_EXIT_STATUS(0);
    }

    EC_FAIL;
EC_CLEANUP:
    EC_EXIT;
}
#endif  /* HAVE_LDAP */
