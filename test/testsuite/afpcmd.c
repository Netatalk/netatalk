/*
 * The Netatalk Test-Suite
 * Copyright (C) 2003 Rafal Lewczuk <rlewczuk@pronet.pl>
 * Copyright (C) 2003 Didier Gautheron <dgautheron@magic.fr>
 * Copyright (C) 2024-2026 Daniel Markstedt <daniel@mindani.net>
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

#include <pwd.h>
#include <stdint.h>
#include <atalk/afp_util.h>

#include "afpclient.h"
#include "testhelper.h"

/* -------------------------------------------*/
static char *dsi_command2str[] = {
    "???",
    "DSIFUNC_CLOSE",          /*!< DSICloseSession */
    "DSIFUNC_CMD",            /*!< DSICommand */
    "DSIFUNC_STAT",           /*!< DSIGetStatus */
    "DSIFUNC_OPEN",           /*!< DSIOpenSession */
    "DSIFUNC_TICKLE",         /*!< DSITickle */
    "DSIFUNC_WRITE",          /*!< DSIWrite */
    "DSI???",
    "DSIFUNC_ATTN",           /*!< DSIAttention */
};

char *afp_error(int error)
{
    char *s;

    switch (ntohl(error)) {
    case AFPERR_ACCESS  :
        /* -5000   permission denied */
        s = "AFPERR_ACCESS  ";
        break;

    case AFPERR_AUTHCONT:
        /* -5001   logincont */
        s = "AFPERR_AUTHCONT";
        break;

    case AFPERR_BADUAM  :
        /* -5002   uam doesn't exist */
        s = "AFPERR_BADUAM  ";
        break;

    case AFPERR_BADVERS :
        /* -5003   bad afp version number */
        s = "AFPERR_BADVERS ";
        break;

    case AFPERR_BITMAP  :
        /* -5004   invalid bitmap */
        s = "AFPERR_BITMAP  ";
        break;

    case AFPERR_CANTMOVE:
        /* -5005   can't move file */
        s = "AFPERR_CANTMOVE";
        break;

    case AFPERR_DENYCONF:
        /* -5006   file synchronization locks conflict */
        s = "AFPERR_DENYCONF";
        break;

    case AFPERR_DIRNEMPT:
        /* -5007   directory not empty */
        s = "AFPERR_DIRNEMPT";
        break;

    case AFPERR_DFULL   :
        /* -5008   disk full */
        s = "AFPERR_DFULL   ";
        break;

    case AFPERR_EOF     :
        /* -5009   end of file -- catsearch and afp_read */
        s = "AFPERR_EOF     ";
        break;

    case AFPERR_BUSY    :
        /* -5010   FileBusy */
        s = "AFPERR_BUSY    ";
        break;

    case AFPERR_FLATVOL :
        /* -5011   volume doesn't support directories */
        s = "AFPERR_FLATVOL ";
        break;

    case AFPERR_NOITEM  :
        /* -5012   ItemNotFound */
        s = "AFPERR_NOITEM  ";
        break;

    case AFPERR_LOCK    :
        /* -5013   LockErr */
        s = "AFPERR_LOCK    ";
        break;

    case AFPERR_MISC    :
        /* -5014   misc. err */
        s = "AFPERR_MISC    ";
        break;

    case AFPERR_NLOCK   :
        /* -5015   no more locks */
        s = "AFPERR_NLOCK   ";
        break;

    case AFPERR_NOSRVR  :
        /* -5016   no response by server at that address */
        s = "AFPERR_NOSRVR  ";
        break;

    case AFPERR_EXIST   :
        /* -5017   object already exists */
        s = "AFPERR_EXIST   ";
        break;

    case AFPERR_NOOBJ   :
        /* -5018   object not found */
        s = "AFPERR_NOOBJ   ";
        break;

    case AFPERR_PARAM   :
        /* -5019   parameter error */
        s = "AFPERR_PARAM   ";
        break;

    case AFPERR_NORANGE :
        /* -5020   no range lock */
        s = "AFPERR_NORANGE ";
        break;

    case AFPERR_RANGEOVR:
        /* -5021   range overlap */
        s = "AFPERR_RANGEOVR";
        break;

    case AFPERR_SESSCLOS:
        /* -5022   session closed */
        s = "AFPERR_SESSCLOS";
        break;

    case AFPERR_NOTAUTH :
        /* -5023   user not authenticated */
        s = "AFPERR_NOTAUTH ";
        break;

    case AFPERR_NOOP    :
        /* -5024   command not supported */
        s = "AFPERR_NOOP    ";
        break;

    case AFPERR_BADTYPE :
        /* -5025   object is the wrong type */
        s = "AFPERR_BADTYPE ";
        break;

    case AFPERR_NFILE   :
        /* -5026   too many files open */
        s = "AFPERR_NFILE   ";
        break;

    case AFPERR_SHUTDOWN:
        /* -5027   server is going down */
        s = "AFPERR_SHUTDOWN";
        break;

    case AFPERR_NORENAME:
        /* -5028   can't rename */
        s = "AFPERR_NORENAME";
        break;

    case AFPERR_NODIR   :
        /* -5029   couldn't find directory */
        s = "AFPERR_NODIR   ";
        break;

    case AFPERR_ITYPE   :
        /* -5030   wrong icon type */
        s = "AFPERR_ITYPE   ";
        break;

    case AFPERR_VLOCK   :
        /* -5031   volume locked */
        s = "AFPERR_VLOCK   ";
        break;

    case AFPERR_OLOCK   :
        /* -5032   object locked */
        s = "AFPERR_OLOCK   ";
        break;

    case AFPERR_CTNSHRD :
        /* -5033   share point contains a share point */
        s = "AFPERR_CTNSHRD ";
        break;

    case AFPERR_NOID    :
        /* -5034   file thread not found */
        s = "AFPERR_NOID    ";
        break;

    case AFPERR_EXISTID :
        /* -5035   file already has an id */
        s = "AFPERR_EXISTID ";
        break;

    case AFPERR_DIFFVOL :
        /* -5036   different volume */
        s = "AFPERR_DIFFVOL ";
        break;

    case AFPERR_CATCHNG :
        /* -5037   catalog has changed */
        s = "AFPERR_CATCHNG ";
        break;

    case AFPERR_SAMEOBJ :
        /* -5038   source file == destination file */
        s = "AFPERR_SAMEOBJ ";
        break;

    case AFPERR_BADID   :
        /* -5039   non-existent file id */
        s = "AFPERR_BADID   ";
        break;

    case AFPERR_PWDSAME :
        /* -5040   same password/can't change password */
        s = "AFPERR_PWDSAME ";
        break;

    case AFPERR_PWDSHORT:
        /* -5041   password too short */
        s = "AFPERR_PWDSHORT";
        break;

    case AFPERR_PWDEXPR :
        /* -5042   password expired */
        s = "AFPERR_PWDEXPR ";
        break;

    case AFPERR_INSHRD  :
        /* -5043   folder being shared is inside a */
        s = "AFPERR_INSHRD  ";
        break;

    case AFPERR_INTRASH :
        /* -5044   shared folder in trash. */
        s = "AFPERR_INTRASH ";
        break;

    case AFPERR_PWDCHNG :
        /* -5045   password needs to be changed */
        s = "AFPERR_PWDCHNG ";
        break;

    case AFPERR_PWDPOLCY:
        /* -5046   password fails policy check */
        s = "AFPERR_PWDPOLCY";
        break;

    case AFPERR_USRLOGIN:
        /* -5047   user already logged on */
        s = "AFPERR_USRLOGIN";
        break;

    case 0				:
        s = "";
        break;

    case -1             :
        s = "EOF";
        break;

    default				:
        s = "unknow";
        break;
    }

    return s;
}

/* --------------------------------------------------- */
const char *AfpNum2name(int num)
{
    switch (num) {
    case AFP_BYTELOCK      :
        return "AFP_BYTELOCK      ";   /*   1 */

    case AFP_CLOSEVOL      :
        return "AFP_CLOSEVOL      ";  	/*   2 */

    case AFP_CLOSEDIR      :
        return "AFP_CLOSEDIR      ";  	/*   3 */

    case AFP_CLOSEFORK     :
        return "AFP_CLOSEFORK     ";  	/*   4 */

    case AFP_COPYFILE      :
        return "AFP_COPYFILE      ";  	/*   5 */

    case AFP_CREATEDIR     :
        return "AFP_CREATEDIR     ";  	/*   6 */

    case AFP_CREATEFILE    :
        return "AFP_CREATEFILE    ";  	/*   7 */

    case AFP_DELETE        :
        return "AFP_DELETE        "; 	/*   8 */

    case AFP_ENUMERATE     :
        return "AFP_ENUMERATE     "; 	/*   9 */

    case AFP_FLUSH         :
        return "AFP_FLUSH         ";	/*	10 */

    case AFP_FLUSHFORK     :
        return "AFP_FLUSHFORK     ";	/*	11 */

    case AFP_GETFORKPARAM  :
        return "AFP_GETFORKPARAM  ";   /*	14 */

    case AFP_GETSRVINFO    :
        return "AFP_GETSRVINFO    "; 	/* 	15 */

    case AFP_GETSRVPARAM   :
        return "AFP_GETSRVPARAM   ";   /*	16 */

    case AFP_GETVOLPARAM   :
        return "AFP_GETVOLPARAM   ";   /*	17 */

    case AFP_LOGIN         :
        return "AFP_LOGIN         ";  	/*  18 */

    case AFP_LOGOUT        :
        return "AFP_LOGOUT        ";  	/*  20 */

    case AFP_MAPID         :
        return "AFP_MAPID         ";   /*  21 */

    case AFP_MAPNAME       :
        return "AFP_MAPNAME       ";   /*  22 */

    case AFP_MOVE          :
        return "AFP_MOVE          ";   /*  23 */

    case AFP_OPENVOL       :
        return "AFP_OPENVOL       ";  	/*  24 */

    case AFP_OPENDIR       :
        return "AFP_OPENDIR       ";  	/*  25 */

    case AFP_OPENFORK      :
        return "AFP_OPENFORK      ";  	/*  26 */

    case AFP_READ		   :
        return "AFP_READ          ";	/*  27 */

    case AFP_RENAME        :
        return "AFP_RENAME        ";   /*  28 */

    case AFP_SETDIRPARAM   :
        return "AFP_SETDIRPARAM   ";   /*  29 */

    case AFP_SETFILEPARAM  :
        return "AFP_SETFILEPARAM  ";   /*  30 */

    case AFP_SETFORKPARAM  :
        return "AFP_SETFORKPARAM  ";   /*  31 */

    case AFP_SETVOLPARAM   :
        return "AFP_SETVOLPARAM   ";   /*  32 */

    case AFP_WRITE 		   :
        return "AFP_WRITE         ";	/*  33 */

    case AFP_GETFLDRPARAM  :
        return "AFP_GETFLDRPARAM  ";	/*  34 */

    case AFP_SETFLDRPARAM  :
        return "AFP_SETFLDRPARAM  ";	/*  35 */

    case AFP_CHANGEPW      :
        return "AFP_CHANGEPW      ";	/*  36 */

    case AFP_GETSRVRMSG    :
        return "AFP_GETSRVRMSG    ";   /*  38 */

    case AFP_CREATEID      :
        return "AFP_CREATEID      ";   /*  39 */

    case AFP_DELETEID      :
        return "AFP_DELETEID      ";   /*  40 */

    case AFP_RESOLVEID     :
        return "AFP_RESOLVEID     ";   /*  41 */

    case AFP_EXCHANGEFILE  :
        return "AFP_EXCHANGEFILE  ";   /*  42 */

    case AFP_CATSEARCH     :
        return "AFP_CATSEARCH     ";   /*  43 */

    case AFP_OPENDT        :
        return "AFP_OPENDT        ";	/*  48 */

    case AFP_CLOSEDT       :
        return "AFP_CLOSEDT       ";	/*	49 */

    case AFP_GETICON       :
        return "AFP_GETICON       ";	/*	51 */

    case AFP_GTICNINFO     :
        return "AFP_GTICNINFO     ";	/*	52 */

    case AFP_ADDAPPL       :
        return "AFP_ADDAPPL       ";  	/*	53 */

    case AFP_RMVAPPL       :
        return "AFP_RMVAPPL       ";  	/*	54 */

    case AFP_GETAPPL       :
        return "AFP_GETAPPL       ";   /*	55 */

    case AFP_ADDCMT        :
        return "AFP_ADDCMT        ";   /*	56 */

    case AFP_RMVCMT        :
        return "AFP_RMVCMT        ";   /*	57 */

    case AFP_GETCMT        :
        return "AFP_GETCMT        ";   /*	58 */

    /* version 3.0 */
    case AFP_BYTELOCK_EXT  :
        return "AFP_BYTELOCK_EXT  ";   /*  59 */

    case AFP_READ_EXT      :
        return "AFP_READ_EXT      ";   /*  60 */

    case AFP_WRITE_EXT     :
        return "AFP_WRITE_EXT     ";   /*  61 */

    case AFP_GETSESSTOKEN  :
        return "AFP_GETSESSTOKEN  ";   /*  64 */

    case AFP_LOGIN_EXT     :
        return "AFP_LOGIN_EXT     ";   /*  63 */

    case AFP_DISCTOLDSESS  :
        return "AFP_DISCTOLDSESS  ";   /*  65 */

    case AFP_ENUMERATE_EXT :
        return "AFP_ENUMERATE_EXT ";   /*  66 */

    case AFP_CATSEARCH_EXT :
        return "AFP_CATSEARCH_EXT ";   /*  67 */

    /* version 3.1 */
    case AFP_ENUMERATE_EXT2:
        return "AFP_ENUMERATE_EXT2";   /*  68 */

    case AFP_ZZZZZ         :
        return "AFP_ZZZZZ         ";   /* 122 */

    /* version 3.2 */
    case AFP_GETACL        :
        return "AFP_GETACL        ";   /* 73 */

    case AFP_GETEXTATTR    :
        return "AFP_GETEXTATTR    ";   /* 69 */

    case AFP_SETEXTATTR    :
        return "AFP_SETEXTATTR    ";   /* 69 */

    case AFP_REMOVEATTR :
        return "AFP_REMOVEATTR ";   /* 70 */

    case AFP_LISTEXTATTR  :
        return "AFP_LISTEXTATTRA  ";   /* 72 */

    case AFP_ADDICON       :
        return "AFP_ADDICON";       	/* 192 */
    }

    return "not yet defined";
}

/* --------------------------------------------------- */
void dump_header(DSI *dsi)
{
    char *s;

    if (Quiet) {
        return;
    }

    if (Verbose) {
        fprintf(stdout, "clientID              %d\n", dsi->clientID);
        fprintf(stdout, "cmdlen                %lu\n\n", dsi->cmdlen);
        fprintf(stdout, "header.dsi_flags      %d %s\n", dsi->header.dsi_flags,
                dsi->header.dsi_flags ? "REPLY" : "REQUEST");
        fprintf(stdout, "header.dsi_command    %d %s\n", dsi->header.dsi_command,
                dsi_command2str[dsi->header.dsi_command]);
        fprintf(stdout, "header.dsi_requestID  %d\n", ntohs(dsi->header.dsi_requestID));
    }

    if (0 != dsi->header.dsi_code || Verbose) {
        fprintf(stdout, "header.dsi_code       %d", ntohl(dsi->header.dsi_code));

        if (dsi->header.dsi_flags) {
            s = afp_error(dsi->header.dsi_code);
        } else {
            s = "";
        }

        fprintf(stdout, "\t%s\n", s);
    }

    if (Verbose) {
        fprintf(stdout, "header.dsi_len        %d\n\n", ntohl(dsi->header.dsi_len));
    }

    if (Verbose && dsi->header.dsi_command == DSIFUNC_ATTN) {
        uint16_t i;
        memcpy(&i, dsi->commands, sizeof(i));
        fprintf(stdout, "\t %x\n",  ntohs(i));
    }
}

/* --------------------------------------------------- */
void dump_open(DSI *dsi)
{
    uint32_t i = 0;

    /* parse options */
    while (i < dsi->cmdlen) {
        switch (dsi->commands[i++]) {
        case DSIOPT_ATTNQUANT:
            memcpy(&dsi->attn_quantum, dsi->commands + i + 1, dsi->commands[i]);
            dsi->attn_quantum = ntohl(dsi->attn_quantum);
            fprintf(stdout, "\tDSIOPT_ATTNQUANT %x\n", dsi->attn_quantum);
            break;

        case DSIOPT_SERVQUANT:
            memcpy(&dsi->server_quantum, dsi->commands + i + 1, dsi->commands[i]);
            dsi->server_quantum = ntohl(dsi->server_quantum);
            fprintf(stdout, "\tDSIOPT_SERVQUANT %x\n", dsi->server_quantum);
            break;

        default:
            fprintf(stdout, "\tunknow %d\n", dsi->commands[i - 1]);
            break;
        }

        /* forward past length tag + length */
        i += dsi->commands[i] + 1;
    }

    fprintf(stdout, "=========================\n");
}

/* -----------------------------
	spec violation in netatalk
	FPlogout ==> dsiclose
	Page 209
    Specs                C variable
	string AFPVersion   vers
	string UAM          uam

*/
unsigned int FPopenLogin(CONN *conn, char *vers, char *uam, char *usr,
                         char *pwd)
{
    unsigned int ret;
    struct passwd *p = NULL;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!usr) {
        p = getpwuid(getuid());

        if (!p) {
            return -1;
        }

        usr = p->pw_name;
    }

    if (!Quiet) {
        fprintf(stdout, "[%s] Login Version: \"%s\" uam: \"%s\" user: \"%s\"\n",
                __func__, vers, uam, usr);
    }

    ret = AFPopenLogin(conn, vers, uam, usr, pwd);
    dump_header(dsi);
    return ret;
}

/* -------------
*/
unsigned int FPopenLoginExt(CONN *conn, char *vers, char *uam, char *usr,
                            char *pwd)
{
    unsigned int ret;
    struct passwd *p = NULL;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!usr) {
        p = getpwuid(getuid());

        if (!p) {
            return -1;
        }

        usr = p->pw_name;
    }

    if (!Quiet) {
        fprintf(stdout, "[%s] LoginExt Version: \"%s\" uam: \"%s\" user: \"%s\"\n",
                __func__, vers, uam, usr);
    }

    ret = AFPopenLoginExt_pwd(conn, vers, uam, usr, pwd);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPLogOut(CONN *conn)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Logout\n", __func__);
    }

    ret = AFPLogOut(conn);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPZzzzz(CONN *conn, int flag)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] FPZzzzz enter sleep mode (flag: %i)\n", __func__, flag);
    }

    ret = AFPZzzzz(conn, flag);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPGetSessionToken(CONN *conn, int type, uint32_t time, int len,
                               char *token)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Get Session Token type %d\n", __func__, type);
    }

    ret = AFPGetSessionToken(conn, type, time, len, token);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPDisconnectOldSession(CONN *conn, uint16_t type, int len,
                                    char *token)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Disconnect old session type %d token len %d\n", __func__,
                type, len);
    }

    ret = AFPDisconnectOldSession(conn, type, len, token);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPMapID(CONN *conn, char fn, int id)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Map ID fn %d, id %d\n", __func__, fn, id);
    }

    ret = AFPMapID(conn, fn, id);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPMapName(CONN *conn, char fn, char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Map Name fn %d, name  <%s>\n", __func__, fn, name);
    }

    ret = AFPMapName(conn, fn, name);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPBadPacket(CONN *conn, char fn, char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Bad packet fn %d, name  <%s>\n", __func__, fn, name);
    }

    ret = AFPBadPacket(conn, fn, name);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPGetUserInfo(CONN *conn, char flag, int id, uint16_t bitmap)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Get %s User Info id %d (get %s ID)\n", __func__,
                flag ? "Default" : "", id, (bitmap & 1) ? "User" : "Group");
    }

    ret = AFPGetUserInfo(conn, flag, id, bitmap);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPGetSrvrInfo(CONN *conn)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] get Server info\n", __func__);
    }

    ret = AFPGetSrvrInfo(conn);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPGetSrvrParms(CONN *conn)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] get Server param\n", __func__);
    }

    ret = AFPGetSrvrParms(conn);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPGetSrvrMsg(CONN *conn, uint16_t type, uint16_t bitmap)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] get Server message type %d bitmap %d\n", __func__, type,
                bitmap);
    }

    ret = AFPGetSrvrMsg(conn, type, bitmap);
    dump_header(dsi);
    return ret;
}

/* -------------------------------
	pas bon sur le code d'erreur
	return -1 if error (O is a valid volume ID).
	page 235
*/
uint16_t FPOpenVolFull(CONN *conn, char *vol, uint16_t  bitmap)
{
    uint16_t  volID = 0;
    DSI *dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Open Vol %s bitmap %x\n", __func__, vol, bitmap);
    }

    volID = AFPOpenVol(conn, vol, bitmap);
    dump_header(dsi);
    return !dsi->header.dsi_code ? volID : 0xffff;
}

/* ------------------ */
uint16_t FPOpenVol(CONN *conn, char *vol)
{
    return FPOpenVolFull(conn, vol, (1 << VOLPBIT_VID) | (1 << VOLPBIT_ATTR));
}

/* ------------------------------- */
unsigned int FPCloseVol(CONN *conn, uint16_t vol)
{
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Close Vol %d\n", __func__, vol);
    }

    AFPCloseVol(conn, vol);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
uint16_t  FPOpenDT(CONN *conn, uint16_t vol)
{
    int ofs;
    uint16_t  id = 0xffff, result;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Open Desktop Vol %d\n", __func__, vol);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = dsi_clientID(dsi);
    ofs = 0;
    dsi->commands[ofs++] = AFP_OPENDT;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);

    if (!dsi->header.dsi_code) {
        ofs = 0;
        memcpy(&result, dsi->commands, sizeof(result));
        ofs += sizeof(result);
        memcpy(&result, dsi->commands + ofs, sizeof(result));
        id = result;

        if (!Quiet) {
            fprintf(stdout, "Desktop ID %d\n", id);
        }
    }

    return id;
}

/* ------------------------------- */
unsigned int FPGetIcon(CONN *conn, uint16_t dt, char *creator, char *type,
                       char itype, uint16_t size)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Get Icon Desktop %d creator %s type %s size %d\n",
                __func__, dt, creator, type, size);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = dsi_clientID(dsi);
    ofs = 0;
    dsi->commands[ofs++] =  AFP_GETICON;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &dt, sizeof(dt));
    ofs += sizeof(dt);
    memcpy(dsi->commands + ofs, creator, 4);
    ofs += 4;
    memcpy(dsi->commands + ofs, type, 4);
    ofs += 4;
    dsi->commands[ofs++] = itype;
    dsi->commands[ofs++] = 0;
    size = htons(size);
    memcpy(dsi->commands + ofs, &size, sizeof(size));
    ofs += sizeof(size);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPAddIcon(CONN *conn, uint16_t dt, char *creator, char *type,
                       char itype, uint32_t tag, uint16_t size, char *data)
{
    int ofs;
    DSI *dsi;
    uint16_t temp;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Add Icon Desktop %d creator %s type %s size %d\n",
                __func__, dt, creator, type, size);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_WRITE;
    dsi->header.dsi_requestID = dsi_clientID(dsi);
    ofs = 0;
    dsi->commands[ofs++] =  AFP_ADDICON;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &dt, sizeof(dt));
    ofs += sizeof(dt);
    memcpy(dsi->commands + ofs, creator, 4);
    ofs += 4;
    memcpy(dsi->commands + ofs, type, 4);
    ofs += 4;
    dsi->commands[ofs++] = itype;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &tag, sizeof(tag));
    ofs += sizeof(tag);
    temp = htons(size);
    memcpy(dsi->commands + ofs, &temp, sizeof(temp));
    ofs += sizeof(temp);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen + size);
    dsi->header.dsi_code = htonl(ofs);
    dsi_stream_send(dsi, dsi->commands, ofs);
    dsi_stream_write(dsi, data, size);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPGetIconInfo(CONN *conn, uint16_t dt, unsigned char *creator,
                           uint16_t itype)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Get Icon Desktop %d creator %s itype %d\n", __func__, dt,
                creator, itype);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = dsi_clientID(dsi);
    ofs = 0;
    dsi->commands[ofs++] =  AFP_GTICNINFO;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &dt, sizeof(dt));
    ofs += sizeof(dt);
    memcpy(dsi->commands + ofs, creator, 4);
    ofs += 4;
    itype = htons(itype);
    memcpy(dsi->commands + ofs, &itype, sizeof(itype));
    ofs += sizeof(itype);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPGetVolParam(CONN *conn, uint16_t vol, uint16_t bitmap)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Get Volume Parameters Vol %d  bitmap %x \n", __func__,
                vol, bitmap);
    }

    ret = AFPGetVolParam(conn, vol, bitmap);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPSetVolParam(CONN *conn, uint16_t vol, uint16_t bitmap,
                           struct afp_volume_parms *parms)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Set Volume Parameters Vol %d  bitmap %x \n", __func__,
                vol, bitmap);
    }

    ret = AFPSetVolParam(conn, vol, bitmap, parms);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPCloseDT(CONN *conn, uint16_t vol)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Close Desktop %d\n", __func__, vol);
    }

    ret = AFPCloseDT(conn, vol);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPCloseFork(CONN *conn, uint16_t vol)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Close Fork %d\n", __func__, vol);
    }

    ret = AFPCloseFork(conn, vol);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPFlush(CONN *conn, uint16_t vol)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Flush volume %d\n", __func__, vol);
    }

    ret = AFPFlush(conn, vol);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPByteLock(CONN *conn, uint16_t fork, int end, int mode,
                        int offset, int size)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Byte lock,fork %d, %s, %s, offset: %d, size: %d\n",
                __func__, fork, end ? "end" : "start", mode ? "unlock" : "lock", offset, size);
    }

    ret = AFPByteLock(conn, fork, end, mode, offset, size);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPByteLock_ext(CONN *conn, uint16_t fork, int end, int mode,
                            off_t offset, off_t size)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] FPByteLock_ext: fork: %d, end: %d, mode: %s, offset: %jd, size: %jd\n",
                __func__, fork, end, mode ? "unlock" : "lock", (intmax_t)offset,
                (intmax_t)size);
    }

    ret = AFPByteLock_ext(conn, fork, end, mode, offset, size);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPFlushFork(CONN *conn, uint16_t vol)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Flush fork %d\n", __func__, vol);
    }

    ret = AFPFlushFork(conn, vol);
    dump_header(dsi);
    return ret;
}

/* -------------------------------
*/
unsigned int FPCloseDir(CONN *conn, uint16_t vol, int did)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Close dir vol %d dir 0x%d\n", __func__, vol, htonl(did));
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = dsi_clientID(dsi);
    ofs = 0;
    dsi->commands[ofs++] = AFP_CLOSEDIR;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* -------------------------------
 * FPEnumerate* replies are stored in conn->dsi.data; conn->dsi.cmdlen is
 * their length. Copy a reply before issuing another command that receives
 * into dsi.data.
 */
unsigned int FPEnumerate(CONN *conn,
                         uint16_t vol,
                         int did,
                         char *name,
                         uint16_t f_bitmap,
                         uint16_t d_bitmap)
{
    int ofs;
    uint16_t bitmap;
    int len;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Enumerate Vol %d did : 0x%x <%s>\n", __func__, vol,
                ntohl(did), name);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_ENUMERATE;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    bitmap = htons(f_bitmap);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(d_bitmap);;
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(1024);		/* reqcnt */
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(1);		/* sindex  */
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(DSI_DATASIZ);		/* maxsize  */
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    dsi->commands[ofs++] = 2;		/* long name */
    len = strlen(name);
    dsi->commands[ofs++] = len;
    u2mac(&dsi->commands[ofs], name, len);
    ofs += len;
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}


/* -------------------------------
 * FPEnumerate* replies are stored in conn->dsi.data; conn->dsi.cmdlen is
 * their length. Copy a reply before issuing another command that receives
 * into dsi.data.
 */
unsigned int FPEnumerateFull(CONN *conn,
                             uint16_t vol,
                             uint16_t sindex,
                             uint16_t reqcnt,
                             uint16_t size,
                             int did,
                             char *name,
                             uint16_t f_bitmap,
                             uint16_t d_bitmap)
{
    int ofs;
    uint16_t bitmap;
    int len;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Enumerate Vol %d did : 0x%x <%s> sindex: %u reqcnt: %u\n",
                __func__, vol, ntohl(did), name, sindex, reqcnt);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_ENUMERATE;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    bitmap = htons(f_bitmap);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(d_bitmap);;
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    /* reqcnt */
    bitmap = htons(reqcnt);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    /* sindex */
    bitmap = htons(sindex);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    /* maxsize */
    bitmap = htons(size);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    /* long name */
    dsi->commands[ofs++] = 2;
    len = strlen(name);
    dsi->commands[ofs++] = len;
    u2mac(&dsi->commands[ofs], name, len);
    ofs += len;
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* -------------------------------
*/
unsigned int FPGetFileDirParams(CONN *conn, uint16_t vol, int did, char *name,
                                uint16_t f_bitmap, uint16_t d_bitmap)
{
    int ofs;
    uint16_t bitmap;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] GetFileDirParams Vol %d did : 0x%x <%s>\n", __func__, vol,
                ntohl(did), name);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_GETFLDRPARAM;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    bitmap = htons(f_bitmap);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(d_bitmap);;
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    ofs = FPset_name(conn, ofs, name);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* -------------------------------
*/
unsigned int FPCreateID(CONN *conn, uint16_t vol, int did, char *name)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Create ID Vol: %d did: 0x%x <%s>\n", __func__, vol,
                ntohl(did), name);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_CREATEID;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    ofs = FPset_name(conn, ofs, name);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* -------------------------------
*/
unsigned int FPDeleteID(CONN *conn, uint16_t vol, int did)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Delete ID Vol: %d id: 0x%x \n", __func__, vol,
                ntohl(did));
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_DELETEID;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* -------------------------------
*/
unsigned int FPResolveID(CONN *conn, uint16_t vol, int did, uint16_t bitmap)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Resolve ID Vol: %d id: 0x%x %x\n", __func__, vol,
                ntohl(did), bitmap);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_RESOLVEID;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    bitmap = htons(bitmap);;
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}
/* -------------------------------
 * FPEnumerate* replies are stored in conn->dsi.data; conn->dsi.cmdlen is
 * their length. Copy a reply before issuing another command that receives
 * into dsi.data.
 */
unsigned int FPEnumerate_ext(CONN *conn, uint16_t vol, int did, char *name,
                             uint16_t f_bitmap, uint16_t d_bitmap)
{
    int ofs;
    uint16_t bitmap;
    uint16_t len;
    uint16_t tp;
    uint32_t hint;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Enumerate_ext Vol %d did : 0x%x <%s>\n", __func__, vol,
                ntohl(did), name);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_ENUMERATE_EXT;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    bitmap = htons(f_bitmap);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(d_bitmap);;
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(1024);		/* reqcnt */
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(1);		/* sindex  */
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(DSI_DATASIZ);		/* maxsize  */
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    dsi->commands[ofs++] = 3;		/* UTF8 name */
    hint = htonl(0x08000103);
    memcpy(dsi->commands + ofs, &hint, sizeof(hint));
    ofs += sizeof(hint);
    len = strlen(name);
    tp = htons(len);
    memcpy(dsi->commands + ofs, &tp, sizeof(tp));
    ofs += sizeof(tp);
    memcpy(&dsi->commands[ofs], name, len);
    ofs += len;
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* -------------------------------
 * FPEnumerate* replies are stored in conn->dsi.data; conn->dsi.cmdlen is
 * their length. Copy a reply before issuing another command that receives
 * into dsi.data.
 */
unsigned int FPEnumerate_ext2(CONN *conn, uint16_t vol, int did, char *name,
                              uint16_t f_bitmap, uint16_t d_bitmap)
{
    int ofs;
    uint16_t bitmap;
    uint16_t len;
    uint16_t tp;
    uint32_t hint;
    uint32_t int32;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Enumerate_ext2 Vol %d did : 0x%x <%s>\n", __func__, vol,
                ntohl(did), name);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_ENUMERATE_EXT2;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    bitmap = htons(f_bitmap);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(d_bitmap);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(1024);		/* reqcnt */
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    int32 = htonl(1);		/* sindex  */
    memcpy(dsi->commands + ofs, &int32, sizeof(int32));
    ofs += sizeof(int32);
    int32 = htonl(DSI_DATASIZ);		/* maxsize  */
    memcpy(dsi->commands + ofs, &int32, sizeof(int32));
    ofs += sizeof(int32);
    dsi->commands[ofs++] = 3;		/* UTF8 name */
    hint = htonl(0x08000103);
    memcpy(dsi->commands + ofs, &hint, sizeof(hint));
    ofs += sizeof(hint);
    len = strlen(name);
    tp = htons(len);
    memcpy(dsi->commands + ofs, &tp, sizeof(tp));
    ofs += sizeof(tp);
    memcpy(&dsi->commands[ofs], name, len);
    ofs += len;
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* -------------------------------
 * FPEnumerate* replies are stored in conn->dsi.data; conn->dsi.cmdlen is
 * their length. Copy a reply before issuing another command that receives
 * into dsi.data.
 */
unsigned int FPEnumerateExt2Full(CONN *conn,
                                 uint16_t vol,
                                 uint32_t did,
                                 char *name,
                                 uint16_t f_bitmap,
                                 uint16_t d_bitmap,
                                 uint32_t startindex,
                                 uint16_t reqcount)
{
    int ofs;
    uint16_t bitmap;
    uint16_t len;
    uint16_t tp;
    uint32_t hint;
    uint32_t int32;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] Enumerate_ext2_idx: Vol: %d, did: 0x%x, name: \"%s\", sindex: %u, reqcount: %u\n",
                __func__, vol, ntohl(did), name, startindex, reqcount);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_ENUMERATE_EXT2;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    bitmap = htons(f_bitmap);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(d_bitmap);
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    bitmap = htons(reqcount);		/* reqcnt */
    memcpy(dsi->commands + ofs, &bitmap, sizeof(bitmap));
    ofs += sizeof(bitmap);
    int32 = htonl(startindex);		/* sindex  */
    memcpy(dsi->commands + ofs, &int32, sizeof(int32));
    ofs += sizeof(int32);
    int32 = htonl(DSI_DATASIZ);		/* maxsize  */
    memcpy(dsi->commands + ofs, &int32, sizeof(int32));
    ofs += sizeof(int32);
    dsi->commands[ofs++] = 3;		/* UTF8 name */
    hint = htonl(0x08000103);
    memcpy(dsi->commands + ofs, &hint, sizeof(hint));
    ofs += sizeof(hint);
    len = strlen(name);
    tp = htons(len);
    memcpy(dsi->commands + ofs, &tp, sizeof(tp));
    ofs += sizeof(tp);
    memcpy(&dsi->commands[ofs], name, len);
    ofs += len;
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}


/* -------------------------------
*/
unsigned int FPDelete(CONN *conn, uint16_t vol, int did, char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] FPDelete conn %p Vol %d did : 0x%x <%s>\n", __func__,
                conn, vol, ntohl(did), name);
    }

    ret = AFPDelete(conn, vol, did, name);
    dump_header(dsi);
    return ret;
}

/* -------------------------------
*/
unsigned int FPGetComment(CONN *conn, uint16_t vol, int did, char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Get Comment Vol %d did : 0x%x <%s>\n", __func__, vol,
                ntohl(did), name);
    }

    ret = AFPGetComment(conn, vol, did, name);
    dump_header(dsi);
    return ret;
}

/* -------------------------------
*/
unsigned int FPRemoveComment(CONN *conn, uint16_t vol, int did, char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Remove Comment Vol %d did : 0x%x <%s>\n", __func__, vol,
                ntohl(did), name);
    }

    ret = AFPRemoveComment(conn, vol, did, name);
    dump_header(dsi);
    return ret;
}

/* -------------------------------
*/
unsigned int FPAddComment(CONN *conn, uint16_t vol, int did, char *name,
                          char *cmt)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Add Comment Vol %d did : 0x%x <%s> comment <%s>\n",
                __func__, vol, ntohl(did), name, cmt);
    }

    ret = AFPAddComment(conn, vol, did, name, cmt);
    dump_header(dsi);
    return ret;
}

/* -------------------------------
	depreciate (for variable dir volume)
*/
unsigned int FPOpenDir(CONN *conn, uint16_t vol, int did, char *name)
{
    int ofs;
    int dir = 0;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Open Directory Vol %d did : 0x%x <%s>\n", __func__, vol,
                htonl(did), name);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_OPENDIR;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did));
    ofs += sizeof(did);
    ofs = FPset_name(conn, ofs, name);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);

    if (!dsi->header.dsi_code) {
        ofs = 0;
        memcpy(&dir, dsi->data, sizeof(dir));			/* did */
        ofs += sizeof(dir);

        if (!Quiet) {
            fprintf(stdout, "directory ID 0x%x\n", ntohl(dir));
        }
    }

    return dir;
}

/* -------------------------------- */
unsigned int FPCreateDir(CONN *conn, uint16_t vol, int did, char *name)
{
    int dir = 0;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Create Directory Vol %d did : 0x%x <%s>\n", __func__, vol,
                ntohl(did), name);
    }

    dir = AFPCreateDir(conn, vol, did, name);
    dump_header(dsi);
    return dir;
}

/* -------------------------------
	type : resource or data
*/
uint16_t  FPOpenFork(CONN *conn, uint16_t vol, int type, uint16_t bitmap,
                     int did, char *name, int access)
{
    uint16_t ofork;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Open Fork %s Vol %d did : 0x%x <%s> access %x\n",
                __func__, (type == OPENFORK_DATA) ? "data" : "resource",
                vol, ntohl(did), name, access);
    }

    ofork = AFPOpenFork(conn, vol, type, bitmap, did, name, access);
    dump_header(dsi);

    if (!dsi->header.dsi_code && !Quiet) {
        fprintf(stdout, "fork refnum ID %d\n", ofork);
    }

    return ofork;
}

/* ------------------------- */
unsigned int FPCreateFile(CONN *conn, uint16_t vol, char type, int did,
                          char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Create File %s Vol %d did : 0x%x <%s>\n", __func__,
                type ? "HARD" : "SOFT", vol, ntohl(did), name);
    }

    ret = AFPCreateFile(conn, vol, type, did, name);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPGetForkParam(CONN *conn, uint16_t fork, uint16_t bitmap)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Get Fork param fork %d bitmap 0x%x\n", __func__, fork,
                bitmap);
    }

    ret = AFPGetForkParam(conn, fork, bitmap);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPGetAppl(CONN *conn, uint16_t dt, char *name, uint16_t index,
                       uint16_t bitmap)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] GetAppl DT %d <%s>\n", __func__, dt, name);
    }

    ret = AFPGetAPPL(conn, dt, name, index, bitmap);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPAddAPPL(CONN *conn, uint16_t dt, int did, char *creator,
                       uint32_t tag, char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] AddAPPL DT %d creator: %s tag %x did: 0x%x <%s>\n",
                __func__, dt, creator, tag, htonl(did), name);
    }

    ret = AFPAddAPPL(conn, dt, did, creator, tag, name);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPRemoveAPPL(CONN *conn, uint16_t dt, int did, char *creator,
                          char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] RemoveAPPL DT %d creator: %s did: 0x%x <%s>\n", __func__,
                dt, creator, htonl(did), name);
    }

    ret = AFPRemoveAPPL(conn, dt, did, creator, name);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPSetForkParam(CONN *conn, uint16_t fork,  uint16_t bitmap,
                            off_t size)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Set Fork param fork %d bitmap 0x%x size %ld\n", __func__,
                fork, bitmap, size);
    }

    ret = AFPSetForkParam(conn, fork,  bitmap, size);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPSetDirParms(CONN *conn, uint16_t vol, int did, char *name,
                           uint16_t bitmap,
                           struct afp_filedir_parms *dir)
{
    int ofs;
    uint16_t rbitmap;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Set DirParam 0x%x %s bitmap 0x%x\n", __func__, ntohl(did),
                name, bitmap);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_SETDIRPARAM;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));	/* volume */
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did)); /* directory did */
    ofs += sizeof(did);
    rbitmap = htons(bitmap);
    memcpy(dsi->commands + ofs, &rbitmap, sizeof(bitmap)); /* bitmap */
    ofs += sizeof(bitmap);
    ofs = FPset_name(conn, ofs, name);

    if (ofs & 1) {
        ofs++;
    }

    ofs += afp_filedir_pack(conn, dsi->commands + ofs, dir, 0, bitmap);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPSetFileParams(CONN *conn, uint16_t vol, int did, char *name,
                             uint16_t bitmap,
                             struct afp_filedir_parms *fil)
{
    int ofs;
    uint16_t rbitmap;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Set FilParam 0x%x %s bitmap 0x%x\n", __func__, ntohl(did),
                name, bitmap);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_SETFILEPARAM;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));	/* volume */
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did)); /* directory did */
    ofs += sizeof(did);
    rbitmap = htons(bitmap);
    memcpy(dsi->commands + ofs, &rbitmap, sizeof(bitmap)); /* bitmap */
    ofs += sizeof(bitmap);
    ofs = FPset_name(conn, ofs, name);

    if (ofs & 1) {
        ofs++;
    }

    ofs += afp_filedir_pack(conn, dsi->commands + ofs, fil, bitmap, 0);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPSyncDir(CONN *conn, uint16_t vol, int did)
{
    DSI *dsi;
    unsigned int ofs;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] FPSyncDir 0x%x\n\n", __func__, ntohl(did));
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_SYNCDIR;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));	/* volume */
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did)); /* directory did */
    ofs += sizeof(did);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPCatSearch(CONN *conn, uint16_t vol, uint32_t  nbe, char *pos,
                         uint16_t f_bitmap, uint16_t d_bitmap,
                         uint32_t rbitmap, struct afp_filedir_parms *filedir,
                         struct afp_filedir_parms *filedir2)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] FPCatSearch vol: %d bitmap 0x%x\n", __func__, vol,
                rbitmap);
    }

    ret = AFPCatSearch(conn, vol, nbe, pos, f_bitmap, d_bitmap, rbitmap, filedir,
                       filedir2);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPCatSearchExt(CONN *conn, uint16_t vol, uint32_t  nbe, char *pos,
                            uint16_t f_bitmap, uint16_t d_bitmap,
                            uint32_t rbitmap, struct afp_filedir_parms *filedir,
                            struct afp_filedir_parms *filedir2)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] FPCatSearchExt vol: %d bitmap 0x%x\n", __func__, vol,
                rbitmap);
    }

    ret = AFPCatSearchExt(conn, vol, nbe, pos, f_bitmap, d_bitmap, rbitmap, filedir,
                          filedir2);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPSetFilDirParam(CONN *conn, uint16_t vol, int did, char *name,
                              uint16_t bitmap,
                              struct afp_filedir_parms *fil)
{
    int ofs;
    uint16_t rbitmap;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Set FilDirParam 0x%x <%s> bitmap 0x%x\n", __func__,
                ntohl(did), name, bitmap);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_SETFLDRPARAM;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));	/* volume */
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &did, sizeof(did)); /* directory did */
    ofs += sizeof(did);
    rbitmap = htons(bitmap);
    memcpy(dsi->commands + ofs, &rbitmap, sizeof(bitmap)); /* bitmap */
    ofs += sizeof(bitmap);
    ofs = FPset_name(conn, ofs, name);

    if (ofs & 1) {
        ofs++;
    }

    ofs += afp_filedir_pack(conn, dsi->commands + ofs, fil, bitmap, bitmap);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_cmd_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPCopyFile(CONN *conn, uint16_t svol, int sdid, uint16_t dvol,
                        int ddid, char *src, char *dstdir, char *dst)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Copy File Vol %d did : %d <%s> ==> %s\n", __func__, svol,
                ntohl(sdid), src, dst);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_COPYFILE;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &svol, sizeof(svol));	/* volume */
    ofs += sizeof(svol);
    memcpy(dsi->commands + ofs, &sdid, sizeof(sdid)); /* directory did */
    ofs += sizeof(sdid);
    memcpy(dsi->commands + ofs, &dvol, sizeof(dvol));	/* volume */
    ofs += sizeof(dvol);
    memcpy(dsi->commands + ofs, &ddid, sizeof(ddid)); /* directory did */
    ofs += sizeof(ddid);
    ofs = FPset_name(conn, ofs, src);
    ofs = FPset_name(conn, ofs, dstdir);
    ofs = FPset_name(conn, ofs, dst);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPExchangeFile(CONN *conn, uint16_t vol, int sdid, int ddid,
                            char *src, char *dst)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Exchange File Vol: %d did: 0x%x \"%s\" ==> 0x%x \"%s\"\n",
                __func__, vol, ntohl(sdid), src,
                ntohl(ddid), dst);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_EXCHANGEFILE;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &vol, sizeof(vol));	/* volume */
    ofs += sizeof(vol);
    memcpy(dsi->commands + ofs, &sdid, sizeof(sdid)); /* directory did */
    ofs += sizeof(sdid);
    memcpy(dsi->commands + ofs, &ddid, sizeof(ddid)); /* directory did */
    ofs += sizeof(ddid);
    ofs = FPset_name(conn, ofs, src);
    ofs = FPset_name(conn, ofs, dst);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPMoveAndRename(CONN *conn, uint16_t svol, int sdid, int ddid,
                             char *src, char *dst)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Move and rename Vol: %d did: 0x%x <%s> ==> 0x%x <%s>\n",
                __func__, svol, ntohl(sdid), src, ntohl(ddid), dst);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_MOVE;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &svol, sizeof(svol));	/* volume */
    ofs += sizeof(svol);
    memcpy(dsi->commands + ofs, &sdid, sizeof(sdid)); /* source directory  did */
    ofs += sizeof(sdid);
    memcpy(dsi->commands + ofs, &ddid, sizeof(ddid)); /* directory did */
    ofs += sizeof(ddid);
    ofs = FPset_name(conn, ofs, src);
    ofs = FPset_name(conn, ofs, "");
    ofs = FPset_name(conn, ofs, dst);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}
/* ------------------------------- */
unsigned int FPRename(CONN *conn, uint16_t svol, int sdid, char *src, char *dst)
{
    int ofs;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Rename  File Vol %d did : %d <%s> ==> %s\n", __func__,
                svol, ntohl(sdid), src, dst);
    }

    memset(dsi->commands, 0, DSI_CMDSIZ);
    dsi->header.dsi_flags = DSIFL_REQUEST;
    dsi->header.dsi_command = DSIFUNC_CMD;
    dsi->header.dsi_requestID = htons(dsi_clientID(dsi));
    ofs = 0;
    dsi->commands[ofs++] = AFP_RENAME;
    dsi->commands[ofs++] = 0;
    memcpy(dsi->commands + ofs, &svol, sizeof(svol));	/* volume */
    ofs += sizeof(svol);
    memcpy(dsi->commands + ofs, &sdid, sizeof(sdid)); /* directory did */
    ofs += sizeof(sdid);
    ofs = FPset_name(conn, ofs, src);
    ofs = FPset_name(conn, ofs, dst);
    dsi->datalen = ofs;
    dsi->header.dsi_len = htonl(dsi->datalen);
    dsi->header.dsi_code = 0;
    dsi_stream_send(dsi, dsi->commands, dsi->datalen);
    /* ------------------ */
    dsi_data_receive(dsi);
    dump_header(dsi);
    return dsi->header.dsi_code;
}

/* ------------------------------- */
unsigned int FPReadHeader(DSI *dsi, uint16_t fork, off_t offset, size_t size,
                          char *data)
{
    unsigned int ret;

    if (!Quiet) {
        fprintf(stdout, "[%s] send read header fork %d  offset %lld size %zu\n",
                __func__, fork, (long long)offset, size);
    }

    ret = AFPReadHeader(dsi, fork, offset, size, data);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPReadFooter(DSI *dsi, uint16_t fork, off_t offset, size_t size,
                          char *data)
{
    unsigned int ret;

    if (!Quiet) {
        fprintf(stdout, "[%s] get read reply fork %d  offset %lld size %zu\n",
                __func__, fork, (long long)offset, size);
    }

    ret = AFPReadFooter(dsi, fork, offset, size, data);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPRead(CONN *conn, uint16_t fork, long long offset, int size,
                    char *data)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] read fork %d  offset %lld size %d\n", __func__, fork,
                offset, size);
    }

    ret = AFPRead(conn, fork, offset, size, data);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPRead_ext(CONN *conn, uint16_t fork, off_t offset, off_t size,
                        char *data)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] read ext fork %d  offset %ld size %ld\n", __func__, fork,
                offset, size);
    }

    ret = AFPRead_ext(conn, fork, offset, size, data);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPRead_ext_async(CONN *conn, uint16_t fork, off_t offset,
                              off_t size, char *data)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] read ext fork %d  offset %ld size %ld\n", __func__, fork,
                offset, size);
    }

    ret = AFPRead_ext_async(conn, fork, offset, size, data);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPWriteHeader(DSI *dsi, uint16_t fork, off_t offset, size_t size,
                           char *data, char whence)
{
    unsigned int ret;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] send write header fork %d  offset %lld size %zu from 0x%x\n",
                __func__, fork, (long long)offset, size, (unsigned)whence);
    }

    ret = AFPWriteHeader(dsi, fork, offset, size, data, whence);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPWriteFooter(DSI *dsi, uint16_t fork, off_t offset, size_t size,
                           char *data, char whence)
{
    unsigned int ret;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] get write footer fork %d  offset %lld size %zu from 0x%x\n",
                __func__, fork, (long long)offset, size, (unsigned)whence);
    }

    ret = AFPWriteFooter(dsi, fork, offset, size, data, whence);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPWriteExtHeader(DSI *dsi, uint16_t fork, off_t offset,
                              size_t size, char *data, char whence)
{
    unsigned int ret;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] send write ext header fork %d  offset %lld size %zu from 0x%x\n",
                __func__, fork, (long long)offset, size, (unsigned)whence);
    }

    ret = AFPWriteExtHeader(dsi, fork, offset, size, data, whence);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPWriteExtFooter(DSI *dsi, uint16_t fork, off_t offset,
                              size_t size, char *data, char whence)
{
    unsigned int ret;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] get write ext footer fork %d  offset %lld size %zu from 0x%x\n",
                __func__, fork, (long long)offset, size, (unsigned)whence);
    }

    ret = AFPWriteExtFooter(dsi, fork, offset, size, data, whence);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPWrite(CONN *conn, uint16_t fork, long long offset, int size,
                     char *data, char whence)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] write fork %d  offset %lld size %d from 0x%x\n", __func__,
                fork, offset, size, (unsigned)whence);
    }

    ret = AFPWrite(conn, fork, offset, size, data, whence);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPWrite_ext(CONN *conn, uint16_t fork, off_t  offset, off_t size,
                         char *data, char whence)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] write_ext fork %d  offset %ld size %ld\n", __func__, fork,
                offset, size);
    }

    ret = AFPWrite_ext(conn, fork, offset, size, data, whence);
    dump_header(dsi);
    return ret;
}

/* ------------------------------- */
unsigned int FPWrite_ext_async(CONN *conn, uint16_t fork, off_t  offset,
                               off_t size, char *data, char whence)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] write_ext fork %d  offset %ld size %ld\n", __func__, fork,
                offset, size);
    }

    ret = AFPWrite_ext_async(conn, fork, offset, size, data, whence);
    return ret;
}

unsigned int FPGetACL(CONN *conn, uint16_t vol, int did, uint16_t bitmap,
                      char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout, "[%s] Get ACLs Vol: %d Did: %d <%s> bitmap 0x%x\n", __func__,
                vol, ntohl(did), name, bitmap);
    }

    ret = AFPGetACL(conn, vol, did, bitmap, name);
    dump_header(dsi);
    return ret;
}

unsigned int FPGetExtAttr(CONN *conn, uint16_t vol, int did, uint16_t bitmap,
                          uint16_t maxsize, char *name, char *attr)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] Get extended attr Vol: %d Did: %d <%s> bitmap 0x%x, path: %s, attr: %s\n",
                __func__, vol, ntohl(did), name, bitmap, name, attr);
    }

    ret = AFPGetExtAttr(conn, vol, did, bitmap, maxsize, name, attr);
    dump_header(dsi);
    return ret;
}

unsigned int FPListExtAttr(CONN *conn, uint16_t vol, int did, uint16_t bitmap,
                           int maxsize, char *name)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] Get extended attrs list Vol: %d Did: %d <%s> bitmap 0x%x, path: %s\n",
                __func__, vol, ntohl(did), name, bitmap, name);
    }

    ret = AFPListExtAttr(conn, vol, did, bitmap, maxsize, name);
    dump_header(dsi);
    return ret;
}

unsigned int FPSetExtAttr(CONN *conn, uint16_t vol, int did, uint16_t bitmap,
                          char *name, char *attr, char *data)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] Set extended attr Vol: %d Did: %d <%s> bitmap 0x%x, path: %s, attr: %s, data: %s\n",
                __func__, vol, ntohl(did), name, bitmap, name, attr, data);
    }

    ret = AFPSetExtAttr(conn, vol, did, bitmap, name, attr, data);
    dump_header(dsi);
    return ret;
}


unsigned int FPRemoveExtAttr(CONN *conn, uint16_t vol, int did, uint16_t bitmap,
                             char *name, char *attr)
{
    unsigned int ret;
    DSI *dsi;
    dsi = &conn->dsi;

    if (!Quiet) {
        fprintf(stdout,
                "[%s] Remove extended attr Vol: %d Did: %d <%s> bitmap 0x%x, path: %s, attr: %s\n",
                __func__, vol, ntohl(did), name, bitmap, name, attr);
    }

    ret = AFPRemoveExtAttr(conn, vol, did, bitmap, name, attr);
    dump_header(dsi);
    return ret;
}
