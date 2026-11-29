/*
 * minidroid-wifid: stand-in for wpa_supplicant on the MiniDroid Galaxy S3.
 *
 * The S3's Broadcom BCM4334 is not emulated.  Instead the emulator gives the
 * guest an Ethernet-style TAP interface, wlan0, wired to QEMU user
 * networking (minidroid-netd ... tap wlan0, -device usb-netserial,
 * ethernet=on), and this daemon answers Android's Wi-Fi framework on the
 * wpa_supplicant control interface as if wlan0 were a Wi-Fi adapter that
 * sees one open network, "MiniDroid".  Connecting to it is immediate; the
 * framework then runs its normal DHCP client on wlan0 and gets an address,
 * gateway and DNS from QEMU (10.0.2.0/24).
 *
 * Installed over /system/bin/wpa_supplicant and p2p_supplicant by
 * s3-firmware.py, so init starts it with the stock arguments:
 *   -iwlan0 (socket from init: ANDROID_SOCKET_wpa_wlan0)
 *   -ip2p0  (socket bound at /data/misc/wifi/sockets/p2p0): Wi-Fi Direct,
 *           which only answers so that the framework gives up quietly.
 *
 * Networks are kept in /data/misc/wifi/minidroid-wifid.conf.
 *
 * Built with the NDK for android-16 (scripts/build-guest-tools.sh).
 */
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>

#define TAG "minidroid-wifid"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)

#define AP_SSID     "MiniDroid"
#define AP_BSSID    "02:00:53:33:00:01"
#define AP_FREQ     2437
#define AP_LEVEL    (-45)
#define OWN_ADDR    "02:00:53:33:00:15"     /* minidroid-netd's wlan0 MAC */
#define CONF_PATH   "/data/misc/wifi/minidroid-wifid.conf"
#define SOCK_DIR    "/data/misc/wifi/sockets"
#define AID_WIFI    1010

#define MAX_NETS    16
#define MAX_MON     4
#define REPLY_MAX   4096

/* wpa_supplicant states, as numbered in its control-interface events */
enum { ST_DISCONNECTED = 0, ST_INACTIVE = 2, ST_SCANNING = 3,
       ST_ASSOCIATING = 5, ST_ASSOCIATED = 6, ST_COMPLETED = 9 };
static const char *state_names[] = {
    "DISCONNECTED", "INTERFACE_DISABLED", "INACTIVE", "SCANNING",
    "AUTHENTICATING", "ASSOCIATING", "ASSOCIATED", "4WAY_HANDSHAKE",
    "GROUP_HANDSHAKE", "COMPLETED",
};

struct var { char name[32]; char value[160]; };
struct net {
    int used;
    int disabled;
    struct var vars[24];
    int nvars;
};

static struct net nets[MAX_NETS];
static const char *ifname = "wlan0";
static int p2p;
static int sock = -1;
static struct sockaddr_un monitors[MAX_MON];
static socklen_t monitor_len[MAX_MON];
static int nmon;
static int state = ST_DISCONNECTED;
static int current = -1;            /* connected network id */
static int scan_pending;            /* send SCAN-RESULTS on next tick */
static int connect_pending = -1;    /* network to connect on next tick */

/* ---------------------------------------------------------------------- */

static const char *net_get(int id, const char *name)
{
    if (id < 0 || id >= MAX_NETS || !nets[id].used) {
        return NULL;
    }
    for (int i = 0; i < nets[id].nvars; i++) {
        if (!strcmp(nets[id].vars[i].name, name)) {
            return nets[id].vars[i].value;
        }
    }
    return NULL;
}

static int net_set(int id, const char *name, const char *value)
{
    struct net *n;

    if (id < 0 || id >= MAX_NETS || !nets[id].used) {
        return -1;
    }
    n = &nets[id];
    for (int i = 0; i < n->nvars; i++) {
        if (!strcmp(n->vars[i].name, name)) {
            snprintf(n->vars[i].value, sizeof(n->vars[i].value), "%s", value);
            return 0;
        }
    }
    if (n->nvars >= (int)(sizeof(n->vars) / sizeof(n->vars[0]))) {
        return -1;
    }
    snprintf(n->vars[n->nvars].name, sizeof(n->vars[0].name), "%s", name);
    snprintf(n->vars[n->nvars].value, sizeof(n->vars[0].value), "%s", value);
    n->nvars++;
    return 0;
}

/* ssid without the quotes wpa_supplicant stores around text SSIDs */
static void net_ssid(int id, char *out, size_t len)
{
    const char *v = net_get(id, "ssid");
    size_t n;

    out[0] = 0;
    if (!v) {
        return;
    }
    n = strlen(v);
    if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
        snprintf(out, len, "%.*s", (int)(n - 2), v + 1);
    } else {
        snprintf(out, len, "%s", v);
    }
}

static int net_is_ap(int id)
{
    char ssid[64];
    net_ssid(id, ssid, sizeof(ssid));
    return !strcmp(ssid, AP_SSID);
}

static void save_config(void)
{
    FILE *f = fopen(CONF_PATH ".tmp", "w");

    if (!f) {
        return;
    }
    for (int id = 0; id < MAX_NETS; id++) {
        if (!nets[id].used) {
            continue;
        }
        fprintf(f, "network %d %d\n", id, nets[id].disabled);
        for (int i = 0; i < nets[id].nvars; i++) {
            fprintf(f, "%s=%s\n", nets[id].vars[i].name, nets[id].vars[i].value);
        }
    }
    fclose(f);
    rename(CONF_PATH ".tmp", CONF_PATH);
    chmod(CONF_PATH, 0660);
    chown(CONF_PATH, AID_WIFI, AID_WIFI);
}

static void load_config(void)
{
    char line[256];
    int id = -1;
    FILE *f = fopen(CONF_PATH, "r");

    if (!f) {
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        int nid, dis;
        char *eq;

        line[strcspn(line, "\n")] = 0;
        if (sscanf(line, "network %d %d", &nid, &dis) == 2 &&
            nid >= 0 && nid < MAX_NETS) {
            id = nid;
            nets[id].used = 1;
            nets[id].disabled = dis;
            nets[id].nvars = 0;
        } else if (id >= 0 && (eq = strchr(line, '='))) {
            *eq = 0;
            net_set(id, line, eq + 1);
        }
    }
    fclose(f);
}

/* ---------------------------------------------------------------------- */

static void event(const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    int n;

    memcpy(msg, "<3>", 3);
    va_start(ap, fmt);
    n = vsnprintf(msg + 3, sizeof(msg) - 3, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    for (int i = 0; i < nmon; i++) {
        if (sendto(sock, msg, 3 + n, MSG_DONTWAIT,
                   (struct sockaddr *)&monitors[i], monitor_len[i]) < 0 &&
            (errno == ECONNREFUSED || errno == ENOENT)) {
            /* monitor went away */
            monitors[i] = monitors[nmon - 1];
            monitor_len[i] = monitor_len[nmon - 1];
            nmon--;
            i--;
        }
    }
}

static void set_state(int st, int id)
{
    char ssid[64] = "";

    state = st;
    if (id >= 0) {
        net_ssid(id, ssid, sizeof(ssid));
    }
    event("CTRL-EVENT-STATE-CHANGE id=%d state=%d BSSID=%s SSID=%s",
          id, st, st >= ST_ASSOCIATING ? AP_BSSID : "00:00:00:00:00:00", ssid);
}

static void do_connect(int id)
{
    if (!net_is_ap(id) || nets[id].disabled) {
        return;
    }
    if (state == ST_COMPLETED && current == id) {
        return;
    }
    LOGI("connecting network %d to %s", id, AP_SSID);
    set_state(ST_ASSOCIATING, id);
    set_state(ST_ASSOCIATED, id);
    current = id;
    event("CTRL-EVENT-CONNECTED - Connection to " AP_BSSID
          " completed (auth) [id=%d id_str=]", id);
    set_state(ST_COMPLETED, id);
}

static void do_disconnect(int reason)
{
    if (current >= 0) {
        LOGI("disconnecting network %d", current);
        event("CTRL-EVENT-DISCONNECTED bssid=" AP_BSSID " reason=%d", reason);
    }
    current = -1;
    set_state(ST_DISCONNECTED, -1);
}

/* first enabled network for the AP, or -1 */
static int auto_network(void)
{
    for (int id = 0; id < MAX_NETS; id++) {
        if (nets[id].used && !nets[id].disabled && net_is_ap(id)) {
            return id;
        }
    }
    return -1;
}

/* ---------------------------------------------------------------------- */

static int handle_p2p(const char *cmd, char *out)
{
    if (!strcmp(cmd, "PING")) {
        return sprintf(out, "PONG\n");
    }
    if (!strncmp(cmd, "STATUS", 6)) {
        return sprintf(out, "wpa_state=DISCONNECTED\np2p_device_address="
                       OWN_ADDR "\naddress=" OWN_ADDR "\n");
    }
    if (!strncmp(cmd, "P2P_PEER", 8) || !strncmp(cmd, "P2P_GROUP_ADD", 13) ||
        !strncmp(cmd, "P2P_CONNECT", 11) || !strncmp(cmd, "P2P_INVITE", 10)) {
        return sprintf(out, "FAIL\n");
    }
    return sprintf(out, "OK\n");
}

static int handle(const char *cmd, char *out)
{
    int id, n = 0;
    char ssid[64];

    if (p2p) {
        return handle_p2p(cmd, out);
    }
    if (!strcmp(cmd, "PING")) {
        return sprintf(out, "PONG\n");
    }
    if (!strcmp(cmd, "SCAN") || !strncmp(cmd, "SCAN ", 5) ||
        !strncmp(cmd, "DRIVER SCAN", 11)) {
        scan_pending = 1;
        return sprintf(out, "OK\n");
    }
    if (!strcmp(cmd, "SCAN_RESULTS")) {
        return sprintf(out, "bssid / frequency / signal level / flags / ssid\n"
                       AP_BSSID "\t%d\t%d\t[ESS]\t" AP_SSID "\n",
                       AP_FREQ, AP_LEVEL);
    }
    if (!strncmp(cmd, "BSS ", 4)) {
        /* "BSS RANGE=..." / "BSS 0": one entry, then the end marker */
        if (strstr(cmd, "RANGE=") && !strstr(cmd, "RANGE=0") &&
            !strstr(cmd, "RANGE=ALL")) {
            return 0;
        }
        return sprintf(out, "id=0\nbssid=" AP_BSSID "\nfreq=%d\nlevel=%d\n"
                       "tsf=0000000000000000\nflags=[ESS]\nssid=" AP_SSID
                       "\n====\n", AP_FREQ, AP_LEVEL);
    }
    if (!strcmp(cmd, "LIST_NETWORKS")) {
        n = sprintf(out, "network id / ssid / bssid / flags\n");
        for (id = 0; id < MAX_NETS; id++) {
            if (!nets[id].used) {
                continue;
            }
            net_ssid(id, ssid, sizeof(ssid));
            n += sprintf(out + n, "%d\t%s\tany\t%s\n", id, ssid,
                         id == current ? "[CURRENT]" :
                         nets[id].disabled ? "[DISABLED]" : "");
        }
        return n;
    }
    if (!strcmp(cmd, "ADD_NETWORK")) {
        for (id = 0; id < MAX_NETS && nets[id].used; id++) {
        }
        if (id == MAX_NETS) {
            return sprintf(out, "FAIL\n");
        }
        memset(&nets[id], 0, sizeof(nets[id]));
        nets[id].used = 1;
        nets[id].disabled = 1;
        return sprintf(out, "%d\n", id);
    }
    if (!strncmp(cmd, "SET_NETWORK ", 12)) {
        char name[32], value[160] = "";
        if (sscanf(cmd + 12, "%d %31s %159[^\n]", &id, name, value) < 2 ||
            net_set(id, name, value) < 0) {
            return sprintf(out, "FAIL\n");
        }
        return sprintf(out, "OK\n");
    }
    if (!strncmp(cmd, "GET_NETWORK ", 12)) {
        char name[32];
        const char *v;
        if (sscanf(cmd + 12, "%d %31s", &id, name) != 2 ||
            !(v = net_get(id, name))) {
            return sprintf(out, "FAIL\n");
        }
        /* like wpa_supplicant: secrets are never read back */
        if (!strcmp(name, "psk") || !strncmp(name, "wep_key", 7) ||
            !strcmp(name, "password")) {
            return sprintf(out, "*\n");
        }
        return sprintf(out, "%s\n", v);
    }
    if (!strncmp(cmd, "REMOVE_NETWORK ", 15)) {
        if (!strcmp(cmd + 15, "all")) {
            do_disconnect(3);
            memset(nets, 0, sizeof(nets));
            return sprintf(out, "OK\n");
        }
        id = atoi(cmd + 15);
        if (id < 0 || id >= MAX_NETS || !nets[id].used) {
            return sprintf(out, "FAIL\n");
        }
        if (id == current) {
            do_disconnect(3);
        }
        nets[id].used = 0;
        return sprintf(out, "OK\n");
    }
    if (!strncmp(cmd, "ENABLE_NETWORK ", 15) ||
        !strncmp(cmd, "SELECT_NETWORK ", 15)) {
        int select = cmd[0] == 'S';
        const char *arg = cmd + 15;
        if (!strncmp(arg, "all", 3)) {
            for (id = 0; id < MAX_NETS; id++) {
                nets[id].disabled = 0;
            }
            if (!strstr(arg, "no-connect")) {
                connect_pending = auto_network();
            }
            return sprintf(out, "OK\n");
        }
        id = atoi(arg);
        if (id < 0 || id >= MAX_NETS || !nets[id].used) {
            return sprintf(out, "FAIL\n");
        }
        if (select) {
            for (int j = 0; j < MAX_NETS; j++) {
                nets[j].disabled = nets[j].used && j != id;
            }
        }
        nets[id].disabled = 0;
        if (!strstr(arg, "no-connect")) {
            if (current >= 0 && current != id && select) {
                do_disconnect(3);
            }
            connect_pending = id;
        }
        return sprintf(out, "OK\n");
    }
    if (!strncmp(cmd, "DISABLE_NETWORK ", 16)) {
        const char *arg = cmd + 16;
        for (id = 0; id < MAX_NETS; id++) {
            if (nets[id].used && (!strcmp(arg, "all") || atoi(arg) == id)) {
                nets[id].disabled = 1;
                if (id == current) {
                    do_disconnect(3);
                }
            }
        }
        return sprintf(out, "OK\n");
    }
    if (!strcmp(cmd, "SAVE_CONFIG")) {
        save_config();
        return sprintf(out, "OK\n");
    }
    if (!strcmp(cmd, "RECONNECT") || !strcmp(cmd, "REASSOCIATE") ||
        !strcmp(cmd, "REATTACH")) {
        connect_pending = current >= 0 ? current : auto_network();
        return sprintf(out, "OK\n");
    }
    if (!strcmp(cmd, "DISCONNECT")) {
        do_disconnect(3);
        return sprintf(out, "OK\n");
    }
    if (!strncmp(cmd, "STATUS", 6)) {
        n = 0;
        if (state == ST_COMPLETED && current >= 0) {
            net_ssid(current, ssid, sizeof(ssid));
            n = sprintf(out, "bssid=" AP_BSSID "\nfreq=%d\nssid=%s\nid=%d\n"
                        "mode=station\npairwise_cipher=NONE\ngroup_cipher=NONE\n"
                        "key_mgmt=NONE\n", AP_FREQ, ssid, current);
        }
        n += sprintf(out + n, "wpa_state=%s\naddress=" OWN_ADDR "\n",
                     state_names[state]);
        return n;
    }
    if (!strcmp(cmd, "SIGNAL_POLL")) {
        if (state != ST_COMPLETED) {
            return sprintf(out, "FAIL\n");
        }
        return sprintf(out, "RSSI=%d\nLINKSPEED=54\nNOISE=-95\nFREQUENCY=%d\n",
                       AP_LEVEL, AP_FREQ);
    }
    if (!strcmp(cmd, "DRIVER RSSI") || !strcmp(cmd, "DRIVER RSSI-APPROX")) {
        if (state != ST_COMPLETED) {
            return sprintf(out, "FAIL\n");
        }
        return sprintf(out, AP_SSID " rssi %d\n", AP_LEVEL);
    }
    if (!strcmp(cmd, "DRIVER LINKSPEED")) {
        return sprintf(out, "LinkSpeed 54\n");
    }
    if (!strcmp(cmd, "DRIVER MACADDR")) {
        return sprintf(out, "Macaddr = " OWN_ADDR "\n");
    }
    if (!strcmp(cmd, "DRIVER GETBAND")) {
        return sprintf(out, "Band 0\n");
    }
    if (!strcmp(cmd, "DRIVER GETPOWER")) {
        return sprintf(out, "powermode = 0\n");
    }
    if (!strncmp(cmd, "GET_CAPABILITY", 14)) {
        return sprintf(out, "NONE WPA-PSK\n");
    }
    if (!strncmp(cmd, "WPS_", 4) || !strncmp(cmd, "P2P_", 4) ||
        !strncmp(cmd, "GET ", 4)) {
        return sprintf(out, "FAIL\n");
    }
    /* SET, AP_SCAN, BLACKLIST, BSS_FLUSH, DRIVER START/STOP/RXFILTER-*,
     * DRIVER COUNTRY, DRIVER BTCOEX*, DRIVER SETSUSPENDMODE, ...: accepted */
    if (strncmp(cmd, "SET ", 4) && strncmp(cmd, "AP_SCAN", 7) &&
        strncmp(cmd, "DRIVER ", 7) && strncmp(cmd, "BLACKLIST", 9) &&
        strncmp(cmd, "BSS_FLUSH", 9) && strncmp(cmd, "LEVEL", 5) &&
        strncmp(cmd, "SCAN_INTERVAL", 13) && strncmp(cmd, "STA_AUTOCONNECT", 15)) {
        LOGW("unhandled command \"%s\": OK", cmd);
    }
    return sprintf(out, "OK\n");
}

/* ---------------------------------------------------------------------- */

/* wpa_supplicant's nl80211 driver brings the interface up while it runs */
static void set_if_up(int up)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM, 0);

    if (s < 0) {
        return;
    }
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
        if (up) {
            ifr.ifr_flags |= IFF_UP;
        } else {
            ifr.ifr_flags &= ~IFF_UP;
        }
        if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0) {
            LOGW("cannot bring %s %s: %s", ifname, up ? "up" : "down", strerror(errno));
        }
    }
    close(s);
}

static int open_socket(void)
{
    char env[64];
    const char *fd_str;
    struct sockaddr_un addr;
    int s;

    snprintf(env, sizeof(env), "ANDROID_SOCKET_wpa_%s", ifname);
    fd_str = getenv(env);
    if (fd_str) {
        return atoi(fd_str);            /* created by init ("socket wpa_wlan0") */
    }
    mkdir(SOCK_DIR, 0770);
    s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), SOCK_DIR "/%s", ifname);
    unlink(addr.sun_path);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(s);
        return -1;
    }
    chmod(addr.sun_path, 0660);
    chown(addr.sun_path, AID_WIFI, AID_WIFI);
    return s;
}

int main(int argc, char **argv)
{
    static char cmd[2048], reply[REPLY_MAX];
    time_t started = time(NULL);

    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "-i", 2) && argv[i][2]) {
            ifname = argv[i] + 2;
        }
    }
    p2p = !strncmp(ifname, "p2p", 3);
    sock = open_socket();
    if (sock < 0) {
        LOGW("cannot open the control socket for %s: %s", ifname, strerror(errno));
        return 1;
    }
    if (!p2p) {
        load_config();
        set_if_up(1);
        state = auto_network() >= 0 ? ST_SCANNING : ST_INACTIVE;
    }
    LOGI("serving %s (%s)", ifname, p2p ? "Wi-Fi Direct: none" : "network " AP_SSID);

    for (;;) {
        struct pollfd pfd = { sock, POLLIN, 0 };
        struct sockaddr_un from;
        socklen_t fromlen = sizeof(from);
        ssize_t r;
        int n;

        if (poll(&pfd, 1, 500) <= 0) {
            /* timer tick: deferred scan results and connections */
            if (nmon && scan_pending) {
                scan_pending = 0;
                event("CTRL-EVENT-SCAN-RESULTS ");
            }
            if (nmon && connect_pending >= 0) {
                int id = connect_pending;
                connect_pending = -1;
                do_connect(id);
            }
            /* like wpa_supplicant: join a saved, enabled network on start */
            if (!p2p && nmon && current < 0 && state == ST_DISCONNECTED &&
                time(NULL) - started > 2 && auto_network() >= 0) {
                connect_pending = auto_network();
                started = time(NULL) + 3600 * 24 * 365;
            }
            continue;
        }
        r = recvfrom(sock, cmd, sizeof(cmd) - 1, 0, (struct sockaddr *)&from, &fromlen);
        if (r <= 0) {
            continue;
        }
        cmd[r] = 0;
        while (r > 0 && (cmd[r - 1] == '\n' || cmd[r - 1] == 0)) {
            cmd[--r] = 0;
        }
        LOGD("%s: %s", ifname, cmd);
        if (!strcmp(cmd, "ATTACH")) {
            if (nmon < MAX_MON) {
                monitors[nmon] = from;
                monitor_len[nmon++] = fromlen;
            }
            sendto(sock, "OK\n", 3, 0, (struct sockaddr *)&from, fromlen);
            /* like wpa_supplicant: tell the new monitor where we are */
            if (!p2p) {
                set_state(state, current);
            }
            continue;
        } else if (!strcmp(cmd, "DETACH")) {
            for (int i = 0; i < nmon; i++) {
                if (monitor_len[i] == fromlen && !memcmp(&monitors[i], &from, fromlen)) {
                    monitors[i] = monitors[--nmon];
                    monitor_len[i] = monitor_len[nmon];
                    break;
                }
            }
            n = sprintf(reply, "OK\n");
        } else if (!strcmp(cmd, "TERMINATE")) {
            sendto(sock, "OK\n", 3, 0, (struct sockaddr *)&from, fromlen);
            event("CTRL-EVENT-TERMINATING ");
            if (!p2p) {
                set_if_up(0);
            }
            return 0;
        } else {
            n = handle(cmd, reply);
        }
        if (n >= 0) {               /* an empty reply is valid (BSS) */
            sendto(sock, reply, n, 0, (struct sockaddr *)&from, fromlen);
        }
    }
}
