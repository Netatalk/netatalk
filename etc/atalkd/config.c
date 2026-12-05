/*
 * Copyright (C) 2025-2026 Daniel Markstedt <daniel@mindani.net>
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
 *
 * The permission notice below remains in effect for the material to which
 * it applies. It does not separately license the work of later contributors.
 *
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved. See COPYRIGHT.
 */

/*!
 * @file
 * @brief Reading and writing atalkd.conf, with the kernel interface list as the
 * fallback
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <net/if.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __svr4__
#include <sys/sockio.h>
#include <sys/stropts.h>
#endif /* __svr4__ */

#include <atalk/compat.h>
#include <atalk/logger.h>
#include <atalk/unicode.h>
#include <atalk/util.h>
#include <netatalk/at.h>

#include "interface.h"
#include "multicast.h"
#include "parseline.h"
#include "rtmp.h"
#include "zip.h"
#include "list.h"
#include "main.h"

#ifndef IFF_SLAVE /* a little backward compatibility */
#define IFF_SLAVE 0
#endif /* IFF_SLAVE */

int router(struct interface *iface, char **av);
int dontroute(struct interface *iface, char **av);
int seed(struct interface *iface, char **av);
int phase(struct interface *iface, char **av);
int net(struct interface *iface, char **av);
int addr(struct interface *iface, char **av);
int zone(struct interface *iface, char **av);

static const struct param {
    char	*p_name;
    int	(*p_func)(struct interface *iface, char **av);
} params[] = {
    { "router", router },
    { "dontroute", dontroute },
    { "seed",	seed },
    { "phase",	phase },
    { "net",	net },
    { "addr",	addr },
    { "zone",	zone }
};

#define MAXLINELEN 2048

/*!
 * @brief Rewrite atalkd.conf with the configuration that atalkd settled on
 *
 * The call keeps blank lines and comments, and replaces each configuration
 * line with the state of the next interface. That state holds the name, the
 * routing options, the phase, the net range, the address, and the zones.
 * Lines beyond the last interface go away. Without an old file at the default
 * path, each interface gets a line.
 *
 * The call writes a temporary file beside the old one and renames it into
 * place. The temporary file gets the mode of the old file, or 0644 without one.
 *
 * @param[in] cf  configuration file, or NULL for _PATH_ATALKDCONF
 * @returns 0, or -1 when the file lacks the owner write bit or an allocation,
 *          open, write, or rename fails
 */
int writeconf(char *cf)
{
    struct stat		st;
    char		*path, *p, newpath[MAXPATHLEN], line[MAXLINELEN];
    char		**argv;
    FILE		*conf, *newconf;
    struct interface	*iface;
    struct list		*l;
    int			mode = 0644, fd;
    size_t		len;
    char		*zonename;

    if (cf == NULL) {
        path = _PATH_ATALKDCONF;
    } else {
        path = cf;
    }

    /* check if old conf is writable */
    if (stat(path, &st) == 0) {
        if ((st.st_mode & S_IWUSR) == 0) {
            LOG(log_info, logtype_atalkd, "%s not writable, won't rewrite", path);
            return -1;
        }

        mode = st.st_mode;
    }

    if ((p = strrchr(path, '/')) == NULL) {
        strcpy(newpath, _PATH_ATALKDTMP);
    } else {
        snprintf(newpath, sizeof(newpath), "%.*s/%s", (int)(p - path), path,
                 _PATH_ATALKDTMP);
    }

    if ((fd = open(newpath, O_WRONLY | O_CREAT | O_TRUNC, mode)) < 0) {
        LOG(log_error, logtype_atalkd, "%s: %s", newpath, strerror(errno));
        return -1;
    }

    if ((newconf = fdopen(fd, "w")) == NULL) {
        LOG(log_error, logtype_atalkd, "fdreopen %s: %s", newpath, strerror(errno));
        close(fd);
        return -1;
    }

    if ((conf = fopen(path, "r")) == NULL && cf) {
        LOG(log_error, logtype_atalkd, "%s: %s", path, strerror(errno));
        fclose(newconf);
        return -1;
    }

    iface = interfaces->i_next;

    while (conf == NULL || fgets(line, sizeof(line), conf) != NULL) {
        if (conf != NULL) {
            enum atalkd_parse_status status = atalkd_parseline(line, &argv);

            if (status == ATALKD_PARSE_NOMEM) {
                LOG(log_error, logtype_atalkd,
                    "%s: out of memory parsing configuration", path);
                fclose(conf);
                fclose(newconf);
                return -1;
            }

            if (status == ATALKD_PARSE_SYNTAX) {
                LOG(log_error, logtype_atalkd,
                    "%s: invalid quote or escape in configuration", path);
                fclose(conf);
                fclose(newconf);
                return -1;
            }

            if (status == ATALKD_PARSE_IGNORED) {
                if (fputs(line, newconf) == EOF) {
                    LOG(log_error, logtype_atalkd, "fputs: %s", strerror(errno));
                    fclose(conf);
                    fclose(newconf);
                    return -1;
                }

                continue;
            }

            atalkd_freeline(argv);
        }

        /* write real lines */
        if (iface) {
            fprintf(newconf, "%s", iface->i_name);

            if (iface->i_flags & IFACE_RSEED) {
                fprintf(newconf, " -router");
            } else if (iface->i_flags & IFACE_SEED) {
                fprintf(newconf, " -seed");
            }

            if (iface->i_flags & IFACE_DONTROUTE) {
                fprintf(newconf, " -dontroute");
            }

            fprintf(newconf, " -phase %d",
                    (iface->i_flags & IFACE_PHASE1) ? 1 : 2);
            fprintf(newconf, " -net %d", ntohs(iface->i_rt->rt_firstnet));

            if (iface->i_rt->rt_lastnet != iface->i_rt->rt_firstnet) {
                fprintf(newconf, "-%d", ntohs(iface->i_rt->rt_lastnet));
            }

            fprintf(newconf, " -addr %u.%u",
                    ntohs(iface->i_addr.sat_addr.s_net),
                    iface->i_addr.sat_addr.s_node);

            for (l = iface->i_rt->rt_zt; l; l = l->l_next) {
                /* codepage conversion */
                if ((size_t)(-1) == (len = convert_string_allocate(CH_MAC, CH_UNIX,
                                                                   ((struct ziptab *)l->l_data)->zt_name,
                                                                   ((struct ziptab *)l->l_data)->zt_len,
                                                                   &zonename))) {
                    len = ((struct ziptab *)l->l_data)->zt_len;
                    zonename = malloc(len + 1);

                    if (zonename == NULL) {
                        LOG(log_error, logtype_atalkd, "malloc: %s",  strerror(errno));

                        if (conf != NULL) {
                            fclose(conf);
                        }

                        fclose(newconf);
                        return -1;
                    }

                    memcpy(zonename, ((struct ziptab *)l->l_data)->zt_name, len);
                    zonename[len] = '\0';
                }

                if (fputs(" -zone ", newconf) == EOF ||
                        atalkd_write_quoted(newconf, zonename, len) < 0) {
                    LOG(log_error, logtype_atalkd, "writing zone to %s: %s",
                        newpath, strerror(errno));
                    free(zonename);

                    if (conf != NULL) {
                        fclose(conf);
                    }

                    fclose(newconf);
                    return -1;
                }

                free(zonename);
            }

            fprintf(newconf, "\n");
            iface = iface->i_next;

            if (conf == NULL && iface == NULL) {
                break;
            }
        }
    }

    if (conf != NULL) {
        fclose(conf);
    }

    fclose(newconf);

    if (rename(newpath, path) < 0) {
        LOG(log_error, logtype_atalkd, "rename %s to %s: %s", newpath, path,
            strerror(errno));
        return -1;
    }

    return 0;
}

/*!
 * @brief Read the interfaces of atalkd.conf into the interface list
 *
 * Each line names an interface and its options. The second example sets up
 * both phases on one interface.
 * @code
 * interface [ -router ] [ -dontroute ] [ -seed ] [ -phase number ]
 *     [ -net net-range ] [ -addr net.node ] [ -zone zonename ]...
 *
 * le0 -phase 1 -net 7938 -zone Argus
 *
 * le0 -phase 2 -net 8043-8044 -zone Argus -zone "Research Systems"
 * le0 -phase 1 -net 7938 -zone Argus
 * @endcode
 *
 * The network supplies the net range, address, and zones that a line leaves
 * out. Without -seed another router can override the configuration. With
 * -seed, atalkd exits when a phase 2 router reports another net range or
 * default zone. The phase defaults to 2 or to the -1 or -2 option of atalkd.
 * The -addr option can stand in for a -net that is not a range, and the first
 * zone of an interface is its default zone.
 *
 * Each interface has to support AppleTalk and take the AppleTalk multicast
 * address. The call refuses loopback, point-to-point, and slave interfaces,
 * and an interface whose name and phase repeat. An error returns -1 after a
 * message on stderr. Main then calls getifconf, which adds the other kernel
 * interfaces to the ones read so far.
 *
 * @param[in] cf  configuration file, or NULL for _PATH_ATALKDCONF
 * @returns 0 with at least IFBASE interfaces, loopback included, or -1 for a
 *          missing file, an error, or fewer interfaces
 */
int readconf(char *cf)
{
    struct ifreq	ifr;
    struct interface	*iface, *niface;
    char		line[MAXLINELEN], **argv = NULL, *p;
    unsigned int	i, j;
    int			s, cc = 0;
    FILE		*conf;

    if (cf == NULL) {
        p = _PATH_ATALKDCONF;
    } else {
        p = cf;
    }

    if ((conf = fopen(p, "r")) == NULL) {
        return -1;
    }

#ifndef __svr4__

    if ((s = socket(AF_APPLETALK, SOCK_DGRAM, 0)) < 0) {
        perror("socket");
        fclose(conf);
        return -1;
    }

#endif /* __svr4__ */

    while (fgets(line, sizeof(line), conf) != NULL) {
        enum atalkd_parse_status status = atalkd_parseline(line, &argv);

        if (status == ATALKD_PARSE_IGNORED) {
            continue;
        }

        if (status == ATALKD_PARSE_NOMEM) {
            fprintf(stderr, "%s: out of memory parsing configuration\n", p);
            goto read_conf_err;
        }

        if (status == ATALKD_PARSE_SYNTAX) {
            fprintf(stderr, "%s: invalid quote or escape in configuration\n", p);
            goto read_conf_err;
        }

#ifndef __svr4__
        /*
         * Check that av[ 0 ] is a valid interface.
         * Not possible under sysV.
         */
        strlcpy(ifr.ifr_name, argv[0], sizeof(ifr.ifr_name));

        /* for devices that don't support appletalk */
        if ((ioctl(s, SIOCGIFADDR, &ifr) < 0) && (errno == ENODEV)) {
            perror(argv[0]);
            goto read_conf_err;
        }

        if (ioctl(s, SIOCGIFFLAGS, &ifr) < 0) {
            perror(argv[0]);
            goto read_conf_err;
        }

        if (ifr.ifr_flags & (IFF_LOOPBACK | IFF_POINTOPOINT | IFF_SLAVE)) {
            fprintf(stderr, "%s: can't configure.\n", ifr.ifr_name);
            goto read_conf_err;
        }

#ifdef IFF_MULTICAST

        if ((ifr.ifr_flags & IFF_MULTICAST) == 0)
            fprintf(stderr, "%s: multicast may not work properly.\n",
                    ifr.ifr_name);

#endif /* IFF_MULTICAST */

        /* configure hw multicast for this interface. */
        if (addmulti(ifr.ifr_name, NULL) < 0) {
            perror(ifr.ifr_name);
            fprintf(stderr, "Can't configure multicast.\n");
            goto read_conf_err;
        }

#endif /* __svr4__ */

        if ((niface = newiface(argv[0])) == NULL) {
            perror("newiface");
            goto read_conf_err;
        }

        for (i = 1; argv[i]; i += cc) {
            if (argv[i][0] == '-') {
                argv[i]++;
            }

            for (j = 0; j < sizeof(params) / sizeof(params[0]); j++) {
                if (strcmp(argv[i], params[j].p_name) == 0) {
                    if (params[j].p_func != NULL) {
                        cc = (*params[j].p_func)(niface, &argv[i + 1]);

                        if (cc < 0) {
                            goto read_conf_err;
                        }

                        break;
                    }
                }
            }

            if (j >= sizeof(params) / sizeof(params[0])) {
                fprintf(stderr, "%s: attribute not found.\n", argv[i]);
                goto read_conf_err;
            }
        }

        for (iface = interfaces; iface; iface = iface->i_next) {
            if (strcmp(niface->i_name, iface->i_name) == 0 &&
                    (((niface->i_flags & iface->i_flags &
                       (IFACE_PHASE1 | IFACE_PHASE2)) != 0) ||
                     niface->i_flags == 0 || iface->i_flags == 0)) {
                break;
            }
        }

        /* Already have this interface and phase */
        if (iface) {
            fprintf(stderr, "%s already configured!\n", niface->i_name);
            goto read_conf_err;
        }

        if (interfaces == NULL) {
            interfaces = niface;
        } else {
            for (iface = interfaces; iface->i_next; iface = iface->i_next)
                ;

            iface->i_next = niface;
        }

        niface->i_next = NULL;
        atalkd_freeline(argv);
        argv = NULL;
    }

#ifndef __svr4__
    close(s);
#endif /* __svr4__ */
    fclose(conf);

    /*
     * Note: we've added lo0 to the interface list previously, so we must
     * have configured more than one interface...
     */
    for (iface = interfaces, cc = 0; iface; iface = iface->i_next, cc++)
        ;

    if (cc >= IFBASE) {
        return 0;
    } else {
        return -1;
    }

read_conf_err:
    atalkd_freeline(argv);
#ifndef __svr4__
    close(s);
#endif /* __svr4__ */
    fclose(conf);
    return -1;
}

/*ARGSUSED*/
/*!
 * @brief Apply the -router option, which also makes the interface a seed
 *
 * The option has to come before -zone, and it excludes -dontroute.
 *
 * @param[in,out] iface  interface of the line
 * @param[in]     av     words after the option, unused
 * @returns 1, the number of words used, or -1 when -dontroute or -zone came
 *          first
 */
int router(struct interface *iface, char **av _U_)
{
    /* make sure "-router" and "-dontroute" aren't both on the same line. */
    if (iface->i_flags & IFACE_DONTROUTE) {
        fprintf(stderr, "Can't specify both -router and -dontroute.\n");
        return -1;
    }

    /*
     * Check to be sure "-router" is before "-zone".
     */
    if (iface->i_czt) {
        fprintf(stderr, "Must specify -router before -zone.\n");
        return -1;
    }

    /* -router also implies -seed */
    iface->i_flags |= IFACE_RSEED | IFACE_SEED | IFACE_ISROUTER;
    return 1;
}

/*ARGSUSED*/
/*!
 * @brief Apply the -dontroute option, which excludes -router
 *
 * @param[in,out] iface  interface of the line
 * @param[in]     av     words after the option, unused
 * @returns 1, the number of words used, or -1 when -router came first
 */
int dontroute(struct interface *iface, char **av _U_)
{
    /* make sure "-router" and "-dontroute" aren't both on the same line. */
    if (iface->i_flags & IFACE_RSEED) {
        fprintf(stderr, "Can't specify both -router and -dontroute.\n");
        return -1;
    }

    iface->i_flags |= IFACE_DONTROUTE;
    return 1;
}

/*ARGSUSED*/
/*!
 * @brief Apply the -seed option, which has to come before -zone
 *
 * @param[in,out] iface  interface of the line
 * @param[in]     av     words after the option, unused
 * @returns 1, the number of words used, or -1 after a -zone
 */
int seed(struct interface *iface, char **av _U_)
{
    /*
     * Check to be sure "-seed" is before "-zone". we keep the old
     * semantics of just ignoring this in a routerless world.
     */
    if (iface->i_czt) {
        fprintf(stderr, "Must specify -seed before -zone(%s).\n",
                iface->i_czt->zt_name);
        return -1;
    }

    iface->i_flags |= IFACE_SEED;
    return 1;
}

/*!
 * @brief Apply the -phase option, AppleTalk phase 1 or 2
 *
 * @param[in,out] iface  interface of the line
 * @param[in]     av     words after the option, the phase first
 * @returns 2, the number of words used, or -1 for a missing or unknown phase
 */
int phase(struct interface *iface, char **av)
{
    int			n;
    char		*pnum;

    if ((pnum = av[0]) == NULL) {
        fprintf(stderr, "No phase.\n");
        return -1;
    }

    switch (n = atoi(pnum)) {
    case 1 :
        iface->i_flags |= IFACE_PHASE1;
        break;

    case 2 :
        iface->i_flags |= IFACE_PHASE2;
        break;

    default :
        fprintf(stderr, "No phase %d.\n", n);
        return -1;
    }

    return 2;
}

/*!
 * @brief Apply the -net option, a network number or, in phase 2, a range like
 * 8043-8044
 *
 * The phase has to come first, and the range has to hold a configured
 * address. A range marks the route of the interface as extended.
 *
 * @param[in,out] iface  interface of the line, receives its route entry
 * @param[in]     av     words after the option, the network first
 * @returns 2, the number of words used, or -1 for a bad network, a range in
 *          phase 1, a missing phase, or a failed allocation
 */
int net(struct interface *iface, char **av)
{
    char		*nrange;
    char		*stop;
    int			net;

    if ((nrange = av[0]) == NULL) {
        fprintf(stderr, "No network.\n");
        return -1;
    }

    if ((stop = strchr(nrange, '-')) != NULL) {
        stop++;
    }

    net = atoi(nrange);

    if (net < 0 || net >= 0xffff) {
        fprintf(stderr, "Bad network: %d\n", net);
        return -1;
    }

    if (iface->i_rt == NULL && (iface->i_rt = newrt(iface)) == NULL) {
        perror("newrt");
        return -1;
    }

    if (iface->i_flags & IFACE_PHASE1) {
        if (stop != NULL) {
            fprintf(stderr, "Phase 1 doesn't use an address range.\n");
            return -1;
        }

        if (iface->i_caddr.sat_addr.s_net != ATADDR_ANYNET &&
                ntohs(iface->i_caddr.sat_addr.s_net) != net) {
            fprintf(stderr, "Net-range (%u) doesn't match net %u.\n",
                    net, ntohs(iface->i_caddr.sat_addr.s_net));
            return -1;
        }

        iface->i_rt->rt_firstnet = iface->i_rt->rt_lastnet = htons(net);
    } else if (iface->i_flags & IFACE_PHASE2) {
        iface->i_rt->rt_firstnet = htons(net);

        if (stop != NULL) {
            net = atoi(stop);

            if (net < 0 || net >= 0xffff) {
                fprintf(stderr, "Bad network: %d\n", net);
                return -1;
            }
        }

        iface->i_rt->rt_lastnet = htons(net);

        if (iface->i_caddr.sat_addr.s_net != ATADDR_ANYNET &&
                (ntohs(iface->i_rt->rt_firstnet) >
                 ntohs(iface->i_caddr.sat_addr.s_net) ||
                 ntohs(iface->i_rt->rt_lastnet) <
                 ntohs(iface->i_caddr.sat_addr.s_net))) {
            fprintf(stderr, "Net-range (%u-%u) doesn't contain net (%u).\n",
                    ntohs(iface->i_rt->rt_firstnet),
                    ntohs(iface->i_rt->rt_lastnet),
                    ntohs(iface->i_caddr.sat_addr.s_net));
            return -1;
        }

        if (iface->i_rt->rt_firstnet != iface->i_rt->rt_lastnet) {
            iface->i_rt->rt_flags |= RTMPTAB_EXTENDED;
        }
    } else {
        fprintf(stderr, "Must specify phase before networks.\n");
        return -1;
    }

    return 2;
}

/*!
 * @brief Apply the -addr option, a net.node address of the interface
 *
 * When -net came first, the address has to lie in its range. Otherwise the
 * route of the interface becomes the single net of the address.
 *
 * @param[in,out] iface  interface of the line, receives the address
 * @param[in]     av     words after the option, the address first
 * @returns 2, the number of words used, or -1 for a missing or bad address, one
 *          outside the range, or a failed allocation
 */
int addr(struct interface *iface, char **av)
{
    if (av[0] == NULL) {
        fprintf(stderr, "No address.\n");
        return -1;
    }

    if (atalk_aton(av[0], &iface->i_caddr.sat_addr) == 0) {
        fprintf(stderr, "Bad address, %s\n", av[0]);
        return -1;
    }

    if (iface->i_rt) {
        if (ntohs(iface->i_rt->rt_firstnet) >
                ntohs(iface->i_caddr.sat_addr.s_net) ||
                ntohs(iface->i_rt->rt_lastnet) <
                ntohs(iface->i_caddr.sat_addr.s_net)) {
            fprintf(stderr, "Net (%u) not in net-range (%u-%u).\n",
                    ntohs(iface->i_caddr.sat_addr.s_net),
                    ntohs(iface->i_rt->rt_firstnet),
                    ntohs(iface->i_rt->rt_lastnet));
            return -1;
        }
    } else {
        if ((iface->i_rt = newrt(iface)) == NULL) {
            perror("newrt");
            return -1;
        }

        iface->i_rt->rt_firstnet = iface->i_rt->rt_lastnet =
                                       iface->i_caddr.sat_addr.s_net;
    }

    return 2;
}

/*!
 * @brief Apply the -zone option, which counts only on a seed interface
 *
 * The zone name goes from the Unix charset to the Mac charset. The net range
 * has to come first. The first zone stays the default, and each later one
 * goes right after it.
 *
 * @param[in,out] iface  interface of the line, receives the zone
 * @param[in]     av     words after the option, the zone name first
 * @returns 2, the number of words used, or -1 for a missing name, a missing net
 *          range, or a failed allocation
 */
int zone(struct interface *iface, char **av)
{
    struct ziptab	*zt;
    char		*zname;

    if (av[0]  == NULL) {
        fprintf(stderr, "No zone.\n");
        return -1;
    }

    /* codepage conversion */
    if ((size_t)(-1) == convert_string_allocate(CH_UNIX, CH_MAC, av[0], -1,
                                                &zname)) {
        zname = strdup(av[0]);
    }

    /*
     * Only process "-zone" if this interface has "-seed".  We keep our
     * list of configured zones in the interface structure.  Then we can
     * check that the network has given us good zones.
     */
    if (iface->i_flags & IFACE_SEED) {
        if (iface->i_rt == NULL) {
            fprintf(stderr, "Must specify net-range before zones.\n");
            free(zname);
            return -1;
        }

        if ((zt = newzt(strlen(zname), zname)) == NULL) {
            perror("newzt");
            free(zname);
            return -1;
        }

        if (iface->i_czt == NULL) {
            iface->i_czt = zt;
        } else {
            zt->zt_next = iface->i_czt->zt_next;
            iface->i_czt->zt_next = zt;
        }
    }

    free(zname);
    return 2;
}

/*!
 * @brief Add the AppleTalk interfaces of the kernel that the interface list
 * lacks
 *
 * Main calls it when readconf fails. An interface joins the list when it is
 * up and supports AppleTalk, and is not loopback, point-to-point, or slave. It
 * also has to take the AppleTalk multicast address and be new to the list.
 *
 * @returns 0, or -1 when the socket or an allocation fails
 */
int getifconf(void)
{
    struct interface	*iface, *niface;
    struct ifreq        ifr;
    char                **start, **list;
    int			s;

    if ((s = socket(AF_APPLETALK, SOCK_DGRAM, 0)) < 0) {
        perror("socket");
        return -1;
    }

    start = list = getifacelist();

    while (list && *list) {
        strlcpy(ifr.ifr_name, *list, sizeof(ifr.ifr_name));
        list++;

        if (ioctl(s, SIOCGIFFLAGS, &ifr) < 0) {
            continue;
        }

        if (ifr.ifr_flags & (IFF_LOOPBACK | IFF_POINTOPOINT | IFF_SLAVE)) {
            continue;
        }

        if ((ifr.ifr_flags & IFF_UP) == 0) {
            continue;
        }

        /* for devices that don't support appletalk */
        if (ioctl(s, SIOCGIFADDR, &ifr) < 0 && (errno == ENODEV)) {
            continue;
        }

        for (iface = interfaces; iface; iface = iface->i_next) {
            if (strcmp(iface->i_name, ifr.ifr_name) == 0) {
                break;
            }
        }

        /* Already have this interface name */
        if (iface) {
            continue;
        }

#ifdef IFF_MULTICAST

        if ((ifr.ifr_flags & IFF_MULTICAST) == 0)
            fprintf(stderr, "%s: multicast may not work correctly.\n",
                    ifr.ifr_name);

#endif /* IFF_MULTICAST */

        if (addmulti(ifr.ifr_name, NULL) < 0) {
            fprintf(stderr, "%s: disabled.\n", ifr.ifr_name);
            continue;
        }

        if ((niface = newiface(ifr.ifr_name)) == NULL) {
            perror("newiface");
            close(s);
            freeifacelist(start);
            return -1;
        }

        /*
         * Could try to get the address from the kernel...
         */

        if (interfaces == NULL) {
            interfaces = niface;
        } else {
            for (iface = interfaces; iface->i_next; iface = iface->i_next)
                ;

            iface->i_next = niface;
        }

        niface->i_next = NULL;
    }

    freeifacelist(start);
    (void)close(s);
    return 0;
}

/*!
 * @brief Allocate a zeroed interface structure with its name and the AppleTalk
 * family on both addresses
 *
 * @param[in] name  interface name, cut to fit
 * @returns the interface, or NULL when calloc fails
 */
struct interface *newiface(const char *name)
{
    struct interface	*niface;

    if ((niface = (struct interface *)calloc(1, sizeof(struct interface)))
            == NULL) {
        return NULL;
    }

    strlcpy(niface->i_name, name, sizeof(niface->i_name));
#ifdef BSD4_4
    niface->i_addr.sat_len = sizeof(struct sockaddr_at);
    niface->i_caddr.sat_len = sizeof(struct sockaddr_at);
#endif /* BSD4_4 */
    niface->i_addr.sat_family = AF_APPLETALK;
    niface->i_caddr.sat_family = AF_APPLETALK;
    return niface;
}

#ifdef __svr4__
int plumb(void)
{
    struct interface	*iface;
    char		device[MAXPATHLEN + 1], *p, *t;
    int			fd, ppa;
    int			digits = 0;

    for (iface = interfaces; iface != NULL; iface = iface->i_next) {
        if (strcmp(iface->i_name, LOOPIFACE) == 0) {
            continue;
        }

        strcpy(device, "/dev/");
        strcat(device, iface->i_name);

        for (t = device; *t != '\0'; ++t) {
            if (isdigit(*t) == 0) {
                p = t + 1;
            } else {
                digits++;
            }
        }

        if (digits == 0) {
            LOG(log_error, logtype_atalkd, "plumb: invalid device: %s", device);
            return -1;
        }

        ppa = atoi(p);
        *p = '\0';

        if ((fd = open(device, O_RDWR, 0)) < 0) {
            LOG(log_error, logtype_atalkd, "%s: %s", device, strerror(errno));
            return -1;
        }

        if (ioctl(fd, I_PUSH, "ddp") < 0) {
            LOG(log_error, logtype_atalkd, "I_PUSH: %s", strerror(errno));
            close(fd);
            return -1;
        }

        if (ioctl(fd, IF_UNITSEL, ppa) < 0) {
            LOG(log_error, logtype_atalkd, "IF_UNITSEL: %s", strerror(errno));
            close(fd);
            return -1;
        }

        /* configure multicast. */
        if (addmulti(iface->i_name, NULL) < 0) {
            perror(iface->i_name);
            fprintf(stderr, "Can't configure multicast.\n");
            close(fd);
            return -1;
        }

        LOG(log_info, logtype_atalkd, "plumbed %s%d", device, ppa);
        close(fd);
    }

    return 0;
}
#endif /* __svr4__ */
