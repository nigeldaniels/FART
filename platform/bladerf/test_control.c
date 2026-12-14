/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the daemon's real command parser without opening a radio. */
#include <stdio.h>
#include <string.h>

#include "station.h"

int main(int argc, char **argv)
{
    static struct fd_station st;
    static const struct {
        const char *command, *reply;
    } cases[] = {
        { "tx on", "error: bladerf-rx is receive only\n" },
        { "traffic 2,1,64", "error: bladerf-rx is receive only\n" },
        { "traffic 2,0,64,1,udp", "error: bladerf-rx is receive only\n" },
        { "profile 7", "error: bladerf-rx is fixed to profile 8\n" },
        { "profile 1", "error: bladerf-rx is fixed to profile 8\n" },
        { "traffic off", "ok\n" },
        { "profile 8", "ok\nprofile.id=8\n" },
        { "tx", "ok\ntx.active=0\ntx.enable=0\n" },
    };
    char err[256];

    if (argc != 2)
        return 2;
    fd_config_defaults(&st.cfg);
    if (fd_config_load(&st.cfg, argv[1], err, sizeof(err)) ||
        fd_config_finish(&st.cfg, err, sizeof(err))) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    st.phy_info.phy_id = st.cfg.profile;
    st.phy_info.name = fart_phy_profile_get(st.cfg.profile)->name;
    st.tx_enable = st.cfg.tx_enable;
    st.traffic = st.cfg.traffic;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char cmd[64], reply[512] = "";

        snprintf(cmd, sizeof(cmd), "%s", cases[i].command);
        if (fd_ctl_exec(&st, cmd, reply, sizeof(reply)) != 0 ||
            strncmp(reply, cases[i].reply, strlen(cases[i].reply)) ||
            st.tx_enable || st.traffic.on || st.prof_want ||
            st.phy_info.phy_id != 8) {
            fprintf(stderr, "unexpected state or reply for %s: %s\n",
                    cases[i].command, reply);
            return 1;
        }
    }
    return 0;
}
