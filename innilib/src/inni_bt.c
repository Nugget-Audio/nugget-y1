/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Nugget Y1
 * Native MediaTek MT6572 Bluetooth HCI + L2CAP + SDP + A2DP SBC + AVRCP Metadata
 * Reverse-engineered from MT6572 Android 4.2.2 CONNSYS (/dev/stpwmt & /dev/stpbt)
 ****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>

#ifndef makedev
#define makedev(maj, min) (((maj) << 8) | (min))
#endif

#include <sys/socket.h>
#include "innilib.h"
#include "inni_backend.h"
#include "sbc/sbc.h"

/* Standard Linux AF_BLUETOOTH HCI_CHANNEL_USER definitions (zero BlueZ dependency) */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif
#ifndef HCI_CHANNEL_USER
#define HCI_CHANNEL_USER 1
#endif
#ifndef HCIDEVDOWN
#define HCIDEVDOWN _IOW('H', 202, int)
#endif
struct inni_sockaddr_hci {
    sa_family_t    hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};
#include <fdk-aac/aacenc_lib.h>

static struct inni_bt_callbacks bt_cbs = {0};
static bool bt_receiver_auto_connect = false;

void inni_bt_set_callbacks(const struct inni_bt_callbacks *cbs)
{
    if (cbs)
        bt_cbs = *cbs;
    else
        memset(&bt_cbs, 0, sizeof(bt_cbs));
}

void inni_bt_set_receiver_auto_connect(bool enable)
{
    bt_receiver_auto_connect = enable;
}

static inline void inni_bt_audio_connect_hook(void)
{
    if (bt_cbs.on_audio_connect)
        bt_cbs.on_audio_connect();
}

static inline void inni_bt_audio_disconnect_hook(void)
{
    if (bt_cbs.on_audio_disconnect)
        bt_cbs.on_audio_disconnect();
}

static inline void inni_audio_receiver_mode_set(bool enabled)
{
    if (bt_cbs.on_receiver_mode_changed)
        bt_cbs.on_receiver_mode_changed(enabled);
}

static inline void inni_audio_receiver_set_active(bool active, unsigned long sampr)
{
    if (bt_cbs.on_receiver_stream_state)
        bt_cbs.on_receiver_stream_state(active, sampr);
}

static inline size_t inni_audio_receiver_write(const int16_t *samples, size_t frames)
{
    return bt_cbs.on_receiver_pcm ? bt_cbs.on_receiver_pcm(samples, frames) : 0;
}

#define PAIRED_DB_PATH        "/mnt/sdcard/.system/bt_paired.dat"
#define LEGACY_PAIRED_DB_PATH "/mnt/sdcard/.rockbox/bt_paired.dat"
#define PAIRED_MAGIC_V3  0x59314203U /* 'Y1B3' (v3 with pin, volume, and codec) */
#define PAIRED_MAGIC_V2  0x59314202U /* 'Y1B2' (v2 with pin and volume) */
#define PAIRED_MAGIC_V1  0x59314254U /* 'Y1BT' (legacy v1) */

/* HCI H4 Packet Types */
#define HCI_PKT_CMD  0x01
#define HCI_PKT_ACL  0x02
#define HCI_PKT_SCO  0x03
#define HCI_PKT_EVT  0x04

/* L2CAP PSMs */
#define PSM_SDP      0x0001
#define PSM_AVCTP    0x0017
#define PSM_AVDTP    0x0019
#define PSM_BIP      0x001B

/* L2CAP Signaling Commands */
#define L2CAP_CONN_REQ       0x02
#define L2CAP_CONN_RSP       0x03
#define L2CAP_CONF_REQ       0x04
#define L2CAP_CONF_RSP       0x05
#define L2CAP_DISCONN_REQ    0x06
#define L2CAP_DISCONN_RSP    0x07
#define L2CAP_ECHO_REQ       0x08
#define L2CAP_ECHO_RSP       0x09
#define L2CAP_INFO_REQ       0x0A
#define L2CAP_INFO_RSP       0x0B

/* AVDTP Signal IDs */
#define AVDTP_DISCOVER             0x01
#define AVDTP_GET_CAPABILITIES     0x02
#define AVDTP_SET_CONFIGURATION    0x03
#define AVDTP_GET_CONFIGURATION    0x04
#define AVDTP_RECONFIGURE          0x05
#define AVDTP_OPEN                 0x06
#define AVDTP_START                0x07
#define AVDTP_CLOSE                0x08
#define AVDTP_SUSPEND              0x09
#define AVDTP_ABORT                0x0A
#define AVDTP_SECURITY_CONTROL     0x0B
#define AVDTP_GET_ALL_CAPABILITIES 0x0C
#define AVDTP_DELAYREPORT          0x0D

/* Local Fixed L2CAP CIDs & Aux PSMs */
#define PSM_HID_CTRL         0x0011
#define PSM_HID_INTR         0x0013
#define CID_SDP_LOCAL        0x0040
#define CID_AVDTP_SIG_LOCAL  0x0041
#define CID_AVDTP_MED_LOCAL  0x0042
#define CID_AVCTP_LOCAL      0x0043
#define CID_BIP_LOCAL        0x0044
#define CID_HID_CTRL_LOCAL   0x0045
#define CID_HID_INTR_LOCAL   0x0046
#define CID_ATT_FIXED        0x0004

static pthread_mutex_t bt_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t bt_enable_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bt_enable_cond = PTHREAD_COND_INITIALIZER;
static pthread_t bt_thread;
static bool bt_thread_started = false;

static bool bt_target_enabled = false;
static volatile bool bt_receiver_mode = false;
static bool receiver_previous_bt_enabled;
static volatile enum inni_bt_state bt_state = INNI_BT_STATE_OFF;
static volatile bool a2dp_streaming = false;
static volatile bool a2dp_idle_suspended = false;
static volatile bool a2dp_req_resume = false;
static int stpbt_fd = -1;
static pthread_mutex_t stpbt_io_mtx = PTHREAD_MUTEX_INITIALIZER;

static struct inni_bt_device bt_devices[INNI_BT_MAX_DEVICES];
static int bt_num_devices = 0;
static bool bt_paired_devices_loaded = false;
static bool bt_autoconnect_attempted = false;

/* Pending command requests from UI thread */
static volatile bool req_scan = false;
static volatile bool req_connect = false;
static uint8_t req_connect_bdaddr[6];
static int connect_retry_count = 0;
static uint32_t connect_retry_at_ms = 0;
static uint8_t connect_retry_bdaddr[6];
static volatile bool req_disconnect = false;
static volatile bool avrcp_vol_tx_pending = false;
static uint8_t avrcp_vol_tx_target = 0;
static int avrcp_vol_last_sent = -1;
static uint32_t avrcp_vol_last_tx_ms = 0;
static bool pending_switch_connect;
static uint8_t pending_switch_bdaddr[6];
static volatile bool req_connect_explicit = false;
static bool acl_connect_pending = false;
static uint8_t acl_connect_bdaddr[6];
static bool acl_auth_pending = false;
static bool acl_enc_pending = false;
static bool acl_encrypted = false;
static uint8_t acl_auth_retries = 0;
static uint8_t resolving_name_bdaddr[6];
static bool pending_override_connect = false;
static uint8_t pending_override_bdaddr[6];
static uint32_t pending_override_ms = 0;

static bool bt_is_target_enabled(void)
{
    pthread_mutex_lock(&bt_enable_mtx);
    bool enabled = bt_target_enabled;
    pthread_mutex_unlock(&bt_enable_mtx);
    return enabled;
}

static int bt_wake_fd = -1;

static void bt_wake_worker(void)
{
    if (bt_wake_fd >= 0) {
        uint64_t one = 1;
        (void)!write(bt_wake_fd, &one, sizeof(one));
    }
}

static void bt_rfkill_set_soft(bool blocked)
{
    const char *val = blocked ? "1\n" : "0\n";
    for (int i = 0; i < 8; i++) {
        char tpath[64], tbuf[32], spath[64];
        snprintf(tpath, sizeof(tpath), "/sys/class/rfkill/rfkill%d/type", i);
        if (inni_sysfs_read(tpath, tbuf, sizeof(tbuf)) && strstr(tbuf, "bluetooth")) {
            snprintf(spath, sizeof(spath), "/sys/class/rfkill/rfkill%d/soft", i);
            inni_sysfs_write(spath, val);
        }
    }
}

static void bt_set_target_enabled(bool enabled)
{
    pthread_mutex_lock(&bt_enable_mtx);
    bt_target_enabled = enabled;
    if (!enabled)
    {
        a2dp_streaming = false;
        bt_state = INNI_BT_STATE_OFF;
    }
    pthread_cond_broadcast(&bt_enable_cond);
    pthread_mutex_unlock(&bt_enable_mtx);
    bt_wake_worker();
}

static void bt_wait_until_enabled(void)
{
    pthread_mutex_lock(&bt_enable_mtx);
    while (!bt_target_enabled)
        pthread_cond_wait(&bt_enable_cond, &bt_enable_mtx);
    pthread_mutex_unlock(&bt_enable_mtx);
}

/* Active ACL + L2CAP + AVDTP state */
static uint16_t acl_handle = 0xFFFF;
static uint8_t  active_bdaddr[6];
static char     connected_name[64] = "";

/* Multi-device auxiliary connections (Classic remotes + BLE devices) */
struct bt_aux_conn {
    bool     active;
    uint16_t handle;
    uint8_t  bdaddr[6];
    uint8_t  addr_type; /* 0 = public, 1 = random (LE) */
    bool     is_le;
    char     name[64];
    /* Classic L2CAP channels for aux remotes */
    uint16_t cid_avctp_remote;
    uint16_t cid_hid_ctrl_remote;
    uint16_t cid_hid_intr_remote;
    /* BLE GATT / HOGP state */
    uint16_t att_mtu;
    uint16_t hid_start_handle;
    uint16_t hid_end_handle;
    uint8_t  gatt_state; /* 0=idle, 1=mtu, 2=find_hid, 3=find_cccd, 4=subscribing, 5=ready */
    uint16_t cccd_handles[8];
    uint8_t  cccd_count;
    uint8_t  cccd_idx;
};

static struct bt_aux_conn aux_conns[INNI_BT_MAX_CONNECTIONS];
static struct inni_bt_ble_device ble_devices[INNI_BT_BLE_MAX_DEVICES];
static int ble_num_devices = 0;
static volatile bool ble_scanning = false;
static void bt_log(const char *msg);
static int hci_send_cmd(uint16_t opcode, const void *param, uint8_t plen);

static void bt_enter_streaming_power_save(void)
{
    if (bt_receiver_mode)
        return;

    /* 1. Turn off Inquiry/Page Scan while streaming */
    uint8_t scan_off = 0x00;
    hci_send_cmd(0x0C1A, &scan_off, 1);

    /* 2. Stop BLE scanning during BT audio */
    if (ble_scanning)
        inni_bt_ble_stop_scan();

    /* 3. Ensure /dev/eac & MT6323 analog amp are fully powered down during BT audio */
    if (inni_audio_is_open()) {
        inni_audio_close();
        bt_log("Closed /dev/eac & MT6323 analog amp during Bluetooth audio\n");
    }
}
static uint8_t ble_connecting_bdaddr[6];
static uint8_t ble_connecting_addr_type = 0;
static volatile bool ble_connecting = false;
static void (*bt_ble_notify_cb)(const uint8_t bdaddr[6], uint16_t handle,
                                const uint8_t *data, size_t len) = NULL;
static uint8_t  l2cap_ident = 1;
static uint8_t  avdtp_tx_label = 1;

static uint16_t cid_sdp_remote = 0;
static uint16_t cid_avdtp_sig_remote = 0;
static uint16_t cid_avdtp_med_remote = 0;
static uint16_t remote_med_mtu = 672;
static uint16_t cid_avctp_remote = 0;
static uint16_t cid_bip_remote = 0;

static bool avdtp_sig_local_conf_done = false;
static bool avdtp_sig_remote_conf_done = false;
static bool avdtp_med_local_conf_done = false;
static bool avdtp_med_remote_conf_done = false;
static bool avctp_local_conf_done = false;
static bool avctp_remote_conf_done = false;
static bool avctp_conn_requested = false;
static bool avdtp_initiator = false;
static bool avdtp_discover_sent = false;
static bool avdtp_opening_media = false;
static bool avdtp_start_sent = false;
static bool avdtp_sig_conn_requested = false;
static uint32_t acl_connect_ms = 0;
static uint32_t avdtp_sig_ready_ms = 0;
static uint32_t avdtp_discover_ms = 0;
static int avdtp_discover_retries = 0;
static int avdtp_sig_conn_retries = 0;
static uint32_t avdtp_start_ms = 0;
static int avdtp_start_retries = 0;
static uint32_t avdtp_open_ms = 0;
static uint32_t last_sniff_req_ms = 0;
static uint32_t last_l2cap_echo_ms = 0;
static uint32_t pending_switch_ms = 0;
static int sniff_exit_count = 0;
static int bt_autoconnect_retries = 0;
static uint32_t bt_autoconnect_retry_ms = 0;

static uint32_t bt_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}
static uint64_t bt_monotonic_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}
static volatile bool in_sniff_mode = false;
static int acl_max_pkts = 6;
static int acl_mtu = 1021;
static volatile int acl_inflight = 0;
static uint64_t next_a2dp_tx_us = 0;
#define INNI_BT_MIC_RING_FRAMES 4096
static int16_t bt_mic_pcm_ring[INNI_BT_MIC_RING_FRAMES * 2];
static size_t bt_mic_ring_read = 0;
static size_t bt_mic_ring_write = 0;
static pthread_mutex_t bt_mic_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint16_t sco_handle = 0xFFFF;
static volatile bool sco_recording_active = false;
static uint32_t last_pcm_time_ms = 0;
static bool avrcp_play_notify_pending = false;
static uint8_t avrcp_play_notify_label = 0;
static uint8_t avrcp_play_notify_subunit = 0x48;
static bool avrcp_track_notify_pending = false;
static uint8_t avrcp_track_notify_label = 0;
static uint8_t avrcp_track_notify_subunit = 0x48;
static bool avrcp_pos_notify_pending = false;
static uint8_t avrcp_pos_notify_label = 0;
static uint8_t avrcp_pos_notify_subunit = 0x48;
static uint32_t avrcp_last_notified_pos_ms = 0;
static bool avrcp_vol_notify_pending = false;
static uint8_t avrcp_vol_notify_label = 0;
static uint8_t avrcp_vol_notify_subunit = 0x48;
static uint8_t avrcp_abs_volume = 64; /* 0..127 AVRCP 1.4+ Absolute Volume */
static bool avrcp_remote_vol_reg_sent = false;
static bool avrcp_remote_vol_supported = false;
static uint8_t avrcp_remote_vol_reg_label = 0;
static int bt_battery_pct = -1;
static int bt_airpods_left_pct = -1;
static int bt_airpods_right_pct = -1;
static int bt_airpods_case_pct = -1;
static void (*bt_vol_cb)(uint8_t abs_vol) = NULL;
static uint64_t avrcp_track_uid;
static uint8_t avrcp_tx_label = 1;
static char avrcp_title[128];
static char avrcp_artist[128];
static char avrcp_album[128];
static char receiver_title[128];
static char receiver_artist[128];
static char receiver_album[128];
static bool receiver_metadata_request_pending;
static uint8_t receiver_metadata_request_label;
static bool receiver_play_status_request_pending;
static uint8_t receiver_play_status_request_label;
static uint32_t last_receiver_metadata_query_ms;
static uint32_t last_receiver_play_status_query_ms;
static uint32_t receiver_art_generation;
static char receiver_art_handle[96];
static uint32_t receiver_art_connection_id;
static bool receiver_art_has_connection_id;
static bool receiver_art_connect_pending;
static uint8_t receiver_art_data[65536];
static size_t receiver_art_data_size;
static uint8_t receiver_play_status;
static uint32_t receiver_duration_ms;
static uint32_t receiver_position_ms;
static bool bip_local_conf_done;
static bool bip_remote_conf_done;
static bool bip_obex_connected;
static uint32_t avrcp_duration_ms;
static uint32_t avrcp_position_ms;
static uint8_t avrcp_play_status;

static uint8_t remote_seid = 1;
static uint8_t remote_sink_seids[32];
static uint8_t remote_sink_count;
static uint8_t remote_sink_index;
static uint8_t sbc_remote_octet0;
static uint8_t sbc_remote_octet1;
static uint8_t sbc_cfg_octet0 = 0x21; /* 44.1kHz, Joint Stereo */
static uint8_t sbc_cfg_octet1 = 0x15; /* 16 blocks, 8 subbands, Loudness */
static uint8_t sbc_bitpool    = 53;
static uint8_t sbc_remote_min_bitpool = 2;
static uint8_t sbc_remote_max_bitpool = 53;
static bool    sbc_is_xq      = false;
static uint8_t a2dp_active_codec = INNI_BT_CODEC_AAC;
static uint8_t best_sbc_seid  = 0;
static uint8_t best_sbc_o0    = 0;
static uint8_t best_sbc_o1    = 0;
static uint8_t best_sbc_min_bp = 2;
static uint8_t best_sbc_max_bp = 53;
static uint8_t best_aac_seid  = 0;
static uint8_t aac_remote_caps[6];
static uint8_t aac_cfg_caps[6];
static unsigned long aac_sample_rate_hz = 44100;
static uint8_t aac_channels   = 2;
static uint32_t aac_bitrate   = 256000;
static bool    aac_vbr        = false;
static bool    avdtp_endpoint_configured = false;
static uint32_t avdtp_cap_query_ms = 0;

static int sanitize_bt_codec(int codec)
{
    if (codec == INNI_BT_CODEC_AAC)
        return INNI_BT_CODEC_AAC;
    if (codec == INNI_BT_CODEC_SBC_XQ)
        return INNI_BT_CODEC_SBC_XQ;
    return INNI_BT_CODEC_SBC;
}

/* Remote Name Resolution queue after Inquiry */
static bool resolving_names = false;
static int  resolve_idx = 0;

/* Logging helper */
static void bt_log(const char *msg)
{
    inni_log(msg);
}

static void format_bdaddr(const uint8_t bd[6], char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%02X:%02X:%02X:%02X:%02X:%02X",
             bd[5], bd[4], bd[3], bd[2], bd[1], bd[0]);
}

/* ============================================================================
 * Persistent Paired Device Database (/mnt/sdcard/.rockbox/bt_paired.dat)
 * ============================================================================ */
#define PAIRED_MAGIC_V4 0x59314254 /* "Y1BT" */
#define INNI_BT_VOL_UNSET (-1000)

struct paired_db_entry_v4 {
    uint8_t bdaddr[6];
    char    name[64];
    uint8_t link_key[16];
    uint8_t key_type;
    char    pin[16];
    int32_t volume;
    int32_t receiver_volume;
    uint8_t codec;
};

struct paired_db_entry {
    uint8_t bdaddr[6];
    char    name[64];
    uint8_t link_key[16];
    uint8_t key_type;
    char    pin[16];
    int32_t volume;
    uint8_t codec;
};

static void load_paired_devices(void)
{
    int fd = open(PAIRED_DB_PATH, O_RDONLY);
    if (fd < 0)
        fd = open(LEGACY_PAIRED_DB_PATH, O_RDONLY);
    if (fd < 0)
        return;

    uint32_t magic = 0, count = 0;
    if (read(fd, &magic, 4) == 4 && read(fd, &count, 4) == 4)
    {
        if (magic == PAIRED_MAGIC_V4)
        {
            for (uint32_t i = 0; i < count && bt_num_devices < INNI_BT_MAX_DEVICES; i++)
            {
                struct paired_db_entry_v4 e;
                if (read(fd, &e, sizeof(e)) != sizeof(e))
                    break;
                struct inni_bt_device *d = &bt_devices[bt_num_devices++];
                memset(d, 0, sizeof(*d));
                memcpy(d->bdaddr, e.bdaddr, 6);
                strncpy(d->name, e.name, sizeof(d->name) - 1);
                memcpy(d->link_key, e.link_key, 16);
                d->key_type = e.key_type;
                strncpy(d->pin, e.pin, sizeof(d->pin) - 1);
                d->volume = e.volume;
                d->receiver_volume = e.receiver_volume;
                d->codec = (uint8_t)sanitize_bt_codec(e.codec);
                d->paired = true;
                d->rssi = -60;
            }
        }
        else if (magic == PAIRED_MAGIC_V3)
        {
            for (uint32_t i = 0; i < count && bt_num_devices < INNI_BT_MAX_DEVICES; i++)
            {
                struct paired_db_entry e;
                if (read(fd, &e, sizeof(e)) != sizeof(e))
                    break;
                struct inni_bt_device *d = &bt_devices[bt_num_devices++];
                memset(d, 0, sizeof(*d));
                memcpy(d->bdaddr, e.bdaddr, 6);
                strncpy(d->name, e.name, sizeof(d->name) - 1);
                memcpy(d->link_key, e.link_key, 16);
                d->key_type = e.key_type;
                strncpy(d->pin, e.pin, sizeof(d->pin) - 1);
                d->volume = (e.volume == 0) ? INNI_BT_VOL_UNSET : e.volume;
                d->receiver_volume = INNI_BT_VOL_UNSET;
                d->codec = (uint8_t)sanitize_bt_codec(e.codec);
                d->paired = true;
                d->rssi = -60;
            }
        }
        else if (magic == PAIRED_MAGIC_V2)
        {
            struct paired_db_entry_v2 {
                uint8_t bdaddr[6];
                char    name[64];
                uint8_t link_key[16];
                uint8_t key_type;
                char    pin[16];
                int32_t volume;
            };
            for (uint32_t i = 0; i < count && bt_num_devices < INNI_BT_MAX_DEVICES; i++)
            {
                struct paired_db_entry_v2 e;
                if (read(fd, &e, sizeof(e)) != sizeof(e))
                    break;
                struct inni_bt_device *d = &bt_devices[bt_num_devices++];
                memset(d, 0, sizeof(*d));
                memcpy(d->bdaddr, e.bdaddr, 6);
                strncpy(d->name, e.name, sizeof(d->name) - 1);
                memcpy(d->link_key, e.link_key, 16);
                d->key_type = e.key_type;
                strncpy(d->pin, e.pin, sizeof(d->pin) - 1);
                d->volume = e.volume;
                d->codec = INNI_BT_CODEC_AAC;
                d->paired = true;
                d->rssi = -60;
            }
        }
        else if (magic == PAIRED_MAGIC_V1)
        {
            struct legacy_paired_entry {
                uint8_t bdaddr[6];
                char    name[64];
                uint8_t link_key[16];
                uint8_t key_type;
            };
            for (uint32_t i = 0; i < count && bt_num_devices < INNI_BT_MAX_DEVICES; i++)
            {
                struct legacy_paired_entry e;
                if (read(fd, &e, sizeof(e)) != sizeof(e))
                    break;
                struct inni_bt_device *d = &bt_devices[bt_num_devices++];
                memset(d, 0, sizeof(*d));
                memcpy(d->bdaddr, e.bdaddr, 6);
                strncpy(d->name, e.name, sizeof(d->name) - 1);
                memcpy(d->link_key, e.link_key, 16);
                d->key_type = e.key_type;
                d->volume = -15;
                d->codec = INNI_BT_CODEC_AAC;
                d->paired = true;
                d->rssi = -60;
            }
        }
    }
    close(fd);
}

static void save_paired_devices(void)
{
    mkdir("/mnt/sdcard/.system", 0777);
    int fd = open(PAIRED_DB_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return;

    uint32_t magic = PAIRED_MAGIC_V4;
    uint32_t count = 0;
    for (int i = 0; i < bt_num_devices; i++) {
        if (bt_devices[i].paired)
            count++;
    }
    (void)!write(fd, &magic, 4);
    (void)!write(fd, &count, 4);
    for (int i = 0; i < bt_num_devices; i++) {
        if (bt_devices[i].paired) {
            struct paired_db_entry_v4 e;
            memset(&e, 0, sizeof(e));
            memcpy(e.bdaddr, bt_devices[i].bdaddr, 6);
            strncpy(e.name, bt_devices[i].name, sizeof(e.name) - 1);
            memcpy(e.link_key, bt_devices[i].link_key, 16);
            e.key_type = bt_devices[i].key_type;
            strncpy(e.pin, bt_devices[i].pin, sizeof(e.pin) - 1);
            e.volume = bt_devices[i].volume;
            e.receiver_volume = bt_devices[i].receiver_volume;
            e.codec = bt_devices[i].codec;
            (void)!write(fd, &e, sizeof(e));
        }
    }
    close(fd);
}

static struct inni_bt_device *find_or_create_device(const uint8_t bd[6])
{
    for (int i = 0; i < bt_num_devices; i++) {
        if (memcmp(bt_devices[i].bdaddr, bd, 6) == 0)
            return &bt_devices[i];
    }
    if (bt_num_devices >= INNI_BT_MAX_DEVICES) {
        /* Evict oldest unpaired & unconnected entry */
        for (int i = 0; i < bt_num_devices; i++) {
            if (!bt_devices[i].paired && !bt_devices[i].connected) {
                memset(&bt_devices[i], 0, sizeof(bt_devices[i]));
                memcpy(bt_devices[i].bdaddr, bd, 6);
                format_bdaddr(bd, bt_devices[i].name, sizeof(bt_devices[i].name));
                bt_devices[i].volume = -15;
                bt_devices[i].codec = INNI_BT_CODEC_AAC;
                return &bt_devices[i];
            }
        }
        return NULL;
    }
    struct inni_bt_device *d = &bt_devices[bt_num_devices++];
    memset(d, 0, sizeof(*d));
    memcpy(d->bdaddr, bd, 6);
    format_bdaddr(bd, d->name, sizeof(d->name));
    d->volume = -15;
    d->codec = INNI_BT_CODEC_AAC;
    return d;
}

static void move_paired_device_to_end(struct inni_bt_device *device)
{
    int index = (int)(device - bt_devices);
    if (index < 0 || index >= bt_num_devices || !device->paired ||
        index == bt_num_devices - 1)
        return;

    struct inni_bt_device last_used = *device;
    for (int i = index; i + 1 < bt_num_devices; i++)
        bt_devices[i] = bt_devices[i + 1];
    bt_devices[bt_num_devices - 1] = last_used;
    save_paired_devices();
}

static bool is_placeholder_name(const char *name)
{
    /* True if empty or "XX:XX:XX:XX:XX:XX" */
    if (!name || !name[0])
        return true;
    if (strlen(name) == 17 && name[2] == ':' && name[5] == ':' && name[8] == ':')
        return true;
    return false;
}

/* ============================================================================
 * Standard A2DP 8-Subband SBC Encoder + PCM Ringbuffer
 * ============================================================================ */
#define PCM_RING_SAMPLES 16384 /* Stereo int16 sample pairs (64 KB) */
static int16_t pcm_ring[PCM_RING_SAMPLES * 2];
static volatile size_t pcm_ring_r = 0;
static volatile size_t pcm_ring_w = 0;
static uint16_t rtp_seq_num = 1;
static uint32_t rtp_timestamp = 0;
static uint64_t pcm_resample_phase_fp;
static unsigned long pcm_resample_source_rate;
static unsigned long pcm_resample_target_rate;

static void reset_bt_session(void)
{
    sco_handle = 0xFFFF;
    sco_recording_active = false;
    pthread_mutex_lock(&bt_mic_mtx);
    bt_mic_ring_read = 0;
    bt_mic_ring_write = 0;
    pthread_mutex_unlock(&bt_mic_mtx);
    acl_handle = 0xFFFF;
    memset(active_bdaddr, 0, sizeof(active_bdaddr));
    connected_name[0] = '\0';
    cid_sdp_remote = 0;
    cid_avdtp_sig_remote = 0;
    cid_avdtp_med_remote = 0;
    remote_med_mtu = 672;
    cid_avctp_remote = 0;
    cid_bip_remote = 0;
    avdtp_sig_local_conf_done = false;
    avdtp_sig_remote_conf_done = false;
    avdtp_med_local_conf_done = false;
    avdtp_med_remote_conf_done = false;
    avctp_local_conf_done = false;
    avctp_remote_conf_done = false;
    avctp_conn_requested = false;
    avdtp_initiator = false;
    avdtp_discover_sent = false;
    avdtp_opening_media = false;
    avdtp_start_sent = false;
    avdtp_sig_conn_requested = false;
    acl_connect_ms = 0;
    acl_connect_pending = false;
    acl_auth_pending = false;
    acl_enc_pending = false;
    acl_encrypted = false;
    acl_auth_retries = 0;
    avdtp_sig_ready_ms = 0;
    avdtp_discover_ms = 0;
    avdtp_discover_retries = 0;
    avdtp_sig_conn_retries = 0;
    avdtp_start_ms = 0;
    avdtp_start_retries = 0;
    avdtp_open_ms = 0;
    last_sniff_req_ms = 0;
    last_l2cap_echo_ms = 0;
    sniff_exit_count = 0;
    remote_seid = 1;
    memset(remote_sink_seids, 0, sizeof(remote_sink_seids));
    remote_sink_count = 0;
    remote_sink_index = 0;
    sbc_remote_octet0 = 0;
    sbc_remote_octet1 = 0;
    sbc_cfg_octet0 = 0x21;
    sbc_cfg_octet1 = 0x15;
    sbc_bitpool = 53;
    sbc_remote_min_bitpool = 2;
    sbc_remote_max_bitpool = 53;
    sbc_is_xq = false;
    a2dp_active_codec = INNI_BT_CODEC_SBC;
    best_sbc_seid = 0;
    best_sbc_o0 = 0;
    best_sbc_o1 = 0;
    best_sbc_min_bp = 2;
    best_sbc_max_bp = 53;
    best_aac_seid = 0;
    memset(aac_remote_caps, 0, sizeof(aac_remote_caps));
    memset(aac_cfg_caps, 0, sizeof(aac_cfg_caps));
    aac_sample_rate_hz = 44100;
    aac_channels = 2;
    aac_bitrate = 256000;
    aac_vbr = false;
    avdtp_endpoint_configured = false;
    avdtp_cap_query_ms = 0;
    a2dp_streaming = false;
    in_sniff_mode = false;
    acl_inflight = 0;
    next_a2dp_tx_us = 0;
    avrcp_play_notify_pending = false;
    avrcp_track_notify_pending = false;
    avrcp_pos_notify_pending = false;
    avrcp_vol_notify_pending = false;
    avrcp_remote_vol_reg_sent = false;
    avrcp_remote_vol_supported = false;
    bt_battery_pct = -1;
    bt_airpods_left_pct = -1;
    bt_airpods_right_pct = -1;
    bt_airpods_case_pct = -1;
    receiver_metadata_request_pending = false;
    receiver_play_status_request_pending = false;
    receiver_art_connect_pending = false;
    receiver_art_handle[0] = '\0';
    receiver_art_data_size = 0;
    receiver_art_has_connection_id = false;
    receiver_art_connection_id = 0;
    bip_local_conf_done = false;
    bip_remote_conf_done = false;
    bip_obex_connected = false;
    unlink(INNI_BT_RECEIVER_ART_PATH);
    pthread_mutex_lock(&bt_mtx);
    receiver_play_status = 0;
    receiver_duration_ms = 0;
    receiver_position_ms = 0;
    receiver_art_generation++;
    receiver_title[0] = '\0';
    receiver_artist[0] = '\0';
    receiver_album[0] = '\0';
    pthread_mutex_unlock(&bt_mtx);
    last_receiver_metadata_query_ms = 0;
    last_receiver_play_status_query_ms = 0;
    avrcp_tx_label = 1;
    pcm_ring_r = 0;
    pcm_ring_w = 0;
    rtp_seq_num = 1;
    rtp_timestamp = 0;
    pcm_resample_phase_fp = 0;
    pcm_resample_source_rate = 0;
    pcm_resample_target_rate = 0;
}

static sbc_t a2dp_sbc;
static bool  a2dp_sbc_ready = false;
static HANDLE_AACENCODER a2dp_aac_handle = NULL;
static bool  a2dp_aac_ready = false;

static void reinit_a2dp_sbc(void)
{
    uint8_t conf[4] = { sbc_cfg_octet0, sbc_cfg_octet1, 2, sbc_bitpool };
    if (a2dp_sbc_ready) {
        sbc_reinit_a2dp(&a2dp_sbc, 0, conf, sizeof(conf));
    } else {
        if (sbc_init_a2dp(&a2dp_sbc, 0, conf, sizeof(conf)) == 0)
            a2dp_sbc_ready = true;
    }
    if (a2dp_sbc_ready) {
        a2dp_sbc.bitpool = sbc_bitpool;
    }
}

static void uninit_a2dp_aac(void)
{
    if (a2dp_aac_handle) {
        aacEncClose(&a2dp_aac_handle);
        a2dp_aac_handle = NULL;
    }
    a2dp_aac_ready = false;
}

static void reinit_a2dp_aac(void)
{
    uninit_a2dp_aac();
    if (aacEncOpen(&a2dp_aac_handle, 0x01, (UINT)aac_channels) != AACENC_OK) {
        bt_log("fdk-aac aacEncOpen failed\n");
        a2dp_aac_handle = NULL;
        return;
    }
    uint32_t eff_br = aac_bitrate;
    /* Cap AAC bitrate with ~8% headroom so LATM frames NEVER exceed remote L2CAP Media MTU
     * (frames exceeding remote_med_mtu get dropped in drain_a2dp_aac_and_transmit, causing skips). */
    if (remote_med_mtu >= 128 && aac_sample_rate_hz > 0) {
        uint32_t max_au = (uint32_t)(remote_med_mtu - 24);
        uint32_t mtu_br = (uint32_t)(((uint64_t)max_au * 8ULL * (uint64_t)aac_sample_rate_hz * 92ULL) / (1024ULL * 100ULL));
        if (mtu_br >= 64000 && eff_br > mtu_br)
            eff_br = mtu_br;
    }
    /* Keep afterburner OFF at >= 192 kbps (cuts ARMv7 CPU ~2x on single-core 299 MHz
     * so bt_worker_thread never falls behind real-time); ON only below 192 kbps. */
    UINT afterburner = (eff_br >= 192000) ? 0 : 1;
    UINT br_mode = 0; /* CBR by default */
    if (aac_vbr) {
        if (eff_br >= 224000)      br_mode = 5;
        else if (eff_br >= 160000) br_mode = 4;
        else if (eff_br >= 112000) br_mode = 3;
        else                       br_mode = 2;
    }
    CHANNEL_MODE ch_mode = (aac_channels == 1) ? MODE_1 : MODE_2;
    if (aacEncoder_SetParam(a2dp_aac_handle, AACENC_AOT, AOT_AAC_LC) != AACENC_OK ||
        aacEncoder_SetParam(a2dp_aac_handle, AACENC_SAMPLERATE, (UINT)aac_sample_rate_hz) != AACENC_OK ||
        aacEncoder_SetParam(a2dp_aac_handle, AACENC_CHANNELMODE, ch_mode) != AACENC_OK ||
        aacEncoder_SetParam(a2dp_aac_handle, AACENC_CHANNELORDER, 1) != AACENC_OK ||
        aacEncoder_SetParam(a2dp_aac_handle, AACENC_BITRATEMODE, br_mode) != AACENC_OK ||
        (!aac_vbr && aacEncoder_SetParam(a2dp_aac_handle, AACENC_BITRATE, (UINT)eff_br) != AACENC_OK) ||
        aacEncoder_SetParam(a2dp_aac_handle, AACENC_PEAK_BITRATE, (UINT)eff_br) != AACENC_OK ||
        aacEncoder_SetParam(a2dp_aac_handle, AACENC_TRANSMUX, TT_MP4_LATM_MCP1) != AACENC_OK ||
        aacEncoder_SetParam(a2dp_aac_handle, AACENC_HEADER_PERIOD, 1) != AACENC_OK ||
        aacEncoder_SetParam(a2dp_aac_handle, AACENC_AFTERBURNER, afterburner) != AACENC_OK ||
        aacEncEncode(a2dp_aac_handle, NULL, NULL, NULL, NULL) != AACENC_OK) {
        bt_log("fdk-aac SetParam/Init failed\n");
        aacEncClose(&a2dp_aac_handle);
        a2dp_aac_handle = NULL;
        return;
    }
    a2dp_aac_ready = true;
}

static void reinit_a2dp_encoder(void)
{
    if (a2dp_active_codec == INNI_BT_CODEC_AAC)
        reinit_a2dp_aac();
    else
        reinit_a2dp_sbc();
}

static unsigned long a2dp_sample_rate(void)
{
    if (a2dp_active_codec == INNI_BT_CODEC_AAC)
        return aac_sample_rate_hz;
    switch (sbc_cfg_octet0 & 0xF0) {
        case 0x10: return 48000;
        case 0x20: return 44100;
        case 0x40: return 32000;
        case 0x80: return 16000;
        default:   return 44100;
    }
}

static void handle_sco_packet(const uint8_t *pkt, size_t len)
{
    if (len <= 4)
        return;
    uint8_t dlen = pkt[3];
    if (dlen == 0 || (size_t)(4 + dlen) > len)
        return;

    const int16_t *samples = (const int16_t *)&pkt[4];
    size_t sample_count = dlen / sizeof(int16_t);

    pthread_mutex_lock(&bt_mic_mtx);
    for (size_t i = 0; i < sample_count; i++) {
        size_t next = (bt_mic_ring_write + 1) % INNI_BT_MIC_RING_FRAMES;
        if (next == bt_mic_ring_read)
            break;
        int16_t s = samples[i];
        bt_mic_pcm_ring[bt_mic_ring_write * 2]     = s;
        bt_mic_pcm_ring[bt_mic_ring_write * 2 + 1] = s;
        bt_mic_ring_write = next;
    }
    pthread_mutex_unlock(&bt_mic_mtx);
}

/* ============================================================================
 * HCI + L2CAP Transmission Helpers
 * ============================================================================ */
static int hci_send_cmd(uint16_t opcode, const void *param, uint8_t plen)
{
    pthread_mutex_lock(&stpbt_io_mtx);
    if (stpbt_fd < 0) {
        pthread_mutex_unlock(&stpbt_io_mtx);
        return -1;
    }
    uint8_t pkt[260];
    pkt[0] = HCI_PKT_CMD;
    pkt[1] = (uint8_t)(opcode & 0xFF);
    pkt[2] = (uint8_t)((opcode >> 8) & 0xFF);
    pkt[3] = plen;
    if (plen > 0 && param)
        memcpy(&pkt[4], param, plen);

    ssize_t total = 4 + plen;
    ssize_t w = write(stpbt_fd, pkt, total);
    pthread_mutex_unlock(&stpbt_io_mtx);
    return (w == total) ? 0 : -1;
}

static int l2cap_send_pdu_handle(uint16_t handle, uint16_t dcid, bool is_le,
                                 const void *payload, uint16_t len)
{
    pthread_mutex_lock(&stpbt_io_mtx);
    if (stpbt_fd < 0 || handle == 0xFFFF || dcid == 0) {
        pthread_mutex_unlock(&stpbt_io_mtx);
        return -1;
    }
    if (len > 1580) {
        pthread_mutex_unlock(&stpbt_io_mtx);
        return -1;
    }

    /* Static buffers protected by stpbt_io_mtx: avoids >2.6 KB stack usage when
     * called from Rockbox's small audio_thread / WPS stacks (prevents SIGSEGV). */
    static uint8_t l2cap_buf[1588];
    l2cap_buf[0] = (uint8_t)(len & 0xFF);
    l2cap_buf[1] = (uint8_t)((len >> 8) & 0xFF);
    l2cap_buf[2] = (uint8_t)(dcid & 0xFF);
    l2cap_buf[3] = (uint8_t)((dcid >> 8) & 0xFF);
    if (len > 0 && payload)
        memcpy(&l2cap_buf[4], payload, len);

    size_t total_l2cap = (size_t)len + 4;
    size_t max_frag = is_le ? 27 : ((acl_mtu >= 64 && acl_mtu <= 1021) ? (size_t)acl_mtu : 339);
    size_t off = 0;
    while (off < total_l2cap) {
        size_t chunk = total_l2cap - off;
        if (chunk > max_frag)
            chunk = max_frag;

        /* LE ACL first packet uses PB=0x00 (non-auto-flushable); Classic uses PB=0x02 */
        uint8_t pb = (off == 0) ? (is_le ? 0x00 : 0x02) : 0x01;
        uint16_t hdr_handle = (handle & 0x0FFF) | ((uint16_t)pb << 12);

        static uint8_t pkt[1030];
        pkt[0] = HCI_PKT_ACL;
        pkt[1] = (uint8_t)(hdr_handle & 0xFF);
        pkt[2] = (uint8_t)((hdr_handle >> 8) & 0xFF);
        pkt[3] = (uint8_t)(chunk & 0xFF);
        pkt[4] = (uint8_t)((chunk >> 8) & 0xFF);
        memcpy(&pkt[5], &l2cap_buf[off], chunk);

        ssize_t w = write(stpbt_fd, pkt, 5 + chunk);
        if (w != (ssize_t)(5 + chunk)) {
            pthread_mutex_unlock(&stpbt_io_mtx);
            return -1;
        }
        if (!is_le)
            acl_inflight++;
        off += chunk;
    }
    pthread_mutex_unlock(&stpbt_io_mtx);
    return 0;
}

static int l2cap_send_pdu(uint16_t dcid, const void *payload, uint16_t len)
{
    return l2cap_send_pdu_handle(acl_handle, dcid, false, payload, len);
}

static void l2cap_send_sig(uint8_t code, uint8_t ident, const void *data, uint16_t dlen)
{
    uint8_t buf[128];
    if (dlen > sizeof(buf) - 4)
        return;
    buf[0] = code;
    buf[1] = ident;
    buf[2] = (uint8_t)(dlen & 0xFF);
    buf[3] = (uint8_t)((dlen >> 8) & 0xFF);
    if (dlen > 0 && data)
        memcpy(&buf[4], data, dlen);
    l2cap_send_pdu(0x0001, buf, 4 + dlen);
}

static void l2cap_send_conn_req(uint16_t psm, uint16_t scid)
{
    uint8_t req[4];
    req[0] = (uint8_t)(psm & 0xFF);
    req[1] = (uint8_t)((psm >> 8) & 0xFF);
    req[2] = (uint8_t)(scid & 0xFF);
    req[3] = (uint8_t)((scid >> 8) & 0xFF);
    l2cap_send_sig(L2CAP_CONN_REQ, l2cap_ident++, req, 4);
}

static void l2cap_send_conf_req(uint16_t dcid, uint16_t mtu)
{
    uint8_t req[8];
    req[0] = (uint8_t)(dcid & 0xFF);
    req[1] = (uint8_t)((dcid >> 8) & 0xFF);
    req[2] = 0x00;
    req[3] = 0x00;
    req[4] = 0x01; /* Option: MTU */
    req[5] = 0x02; /* Length: 2 */
    req[6] = (uint8_t)(mtu & 0xFF);
    req[7] = (uint8_t)((mtu >> 8) & 0xFF);
    l2cap_send_sig(L2CAP_CONF_REQ, l2cap_ident++, req, 8);
}

/* ============================================================================
 * SDP Server (PSM 0x0001) - Advertises A2DP Source (0x110A) & AVRCP (0x110E)
 * ============================================================================ */
/* Pre-encoded SDP attribute list for A2DP Audio Source (Record 0x00010001) */
static const uint8_t sdp_attr_a2dp_source[] = {
    0x35, 0x38, /* Sequence (56 bytes) */
    /* Attr 0x0000: ServiceRecordHandle = 0x00010001 */
    0x09, 0x00, 0x00, 0x0A, 0x00, 0x01, 0x00, 0x01,
    /* Attr 0x0001: ServiceClassIDList = { 0x110A (AudioSource) } */
    0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x0A,
    /* Attr 0x0004: ProtocolDescriptorList = { { L2CAP (0x0100), PSM=0x0019 }, { AVDTP (0x0019), v1.2 (0x0102) } } */
    0x09, 0x00, 0x04, 0x35, 0x10,
        0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x19,
        0x35, 0x06, 0x19, 0x00, 0x19, 0x09, 0x01, 0x02,
    /* Attr 0x0009: BluetoothProfileDescriptorList = { { AdvancedAudioDistribution (0x110D), v1.2 (0x0102) } } */
    0x09, 0x00, 0x09, 0x35, 0x08,
        0x35, 0x06, 0x19, 0x11, 0x0D, 0x09, 0x01, 0x02,
    /* Attr 0x0311: SupportedFeatures = 0x0001 (Player) */
    0x09, 0x03, 0x11, 0x09, 0x00, 0x01
};

static const uint8_t sdp_attr_a2dp_sink[] = {
    0x35, 0x38,
    0x09, 0x00, 0x00, 0x0A, 0x00, 0x01, 0x00, 0x01,
    0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x0B,
    0x09, 0x00, 0x04, 0x35, 0x10,
        0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x19,
        0x35, 0x06, 0x19, 0x00, 0x19, 0x09, 0x01, 0x02,
    0x09, 0x00, 0x09, 0x35, 0x08,
        0x35, 0x06, 0x19, 0x11, 0x0D, 0x09, 0x01, 0x02,
    0x09, 0x03, 0x11, 0x09, 0x00, 0x01
};

static const uint8_t sdp_attr_avrcp_target[] = {
    0x35, 0x38,
    0x09, 0x00, 0x00, 0x0A, 0x00, 0x01, 0x00, 0x02,
    0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x0C,
    0x09, 0x00, 0x04, 0x35, 0x10,
        0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x17,
        0x35, 0x06, 0x19, 0x00, 0x17, 0x09, 0x01, 0x04,
    0x09, 0x00, 0x09, 0x35, 0x08,
        0x35, 0x06, 0x19, 0x11, 0x0E, 0x09, 0x01, 0x06,
    0x09, 0x03, 0x11, 0x09, 0x00, 0x03
};

static const uint8_t sdp_attr_avrcp_controller[] = {
    0x35, 0x38,
    0x09, 0x00, 0x00, 0x0A, 0x00, 0x01, 0x00, 0x02,
    0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x0F,
    0x09, 0x00, 0x04, 0x35, 0x10,
        0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x17,
        0x35, 0x06, 0x19, 0x00, 0x17, 0x09, 0x01, 0x04,
    0x09, 0x00, 0x09, 0x35, 0x08,
        0x35, 0x06, 0x19, 0x11, 0x0E, 0x09, 0x01, 0x06,
    0x09, 0x03, 0x11, 0x09, 0x00, 0x02
};

static bool sdp_request_is_avrcp(const uint8_t *pdu, uint16_t len)
{
    for (uint16_t i = 5; i + 2 < len; i++) {
        if (pdu[i] == 0x19 && pdu[i + 1] == 0x11 &&
            (pdu[i + 2] == 0x0C || pdu[i + 2] == 0x0E))
            return true;
    }
    return false;
}

static void handle_sdp_pdu(const uint8_t *pdu, uint16_t len)
{
    if (len < 5 || cid_sdp_remote == 0)
        return;

    uint8_t pdu_id = pdu[0];
    uint16_t tid = ((uint16_t)pdu[1] << 8) | pdu[2];
    uint8_t rsp[128];
    bool avrcp = sdp_request_is_avrcp(pdu, len);
    const uint8_t *record = avrcp ?
                            (bt_receiver_mode ? sdp_attr_avrcp_controller :
                                                sdp_attr_avrcp_target) :
                            (bt_receiver_mode ? sdp_attr_a2dp_sink :
                                                sdp_attr_a2dp_source);
    uint16_t record_len = avrcp ? sizeof(sdp_attr_avrcp_target) :
                                  sizeof(sdp_attr_a2dp_source);

    if (pdu_id == 0x02) /* SDP_ServiceSearchRequest */
    {
        uint32_t handle = avrcp ? 0x00010002 : 0x00010001;
        rsp[0] = 0x03; /* SDP_ServiceSearchResponse */
        rsp[1] = (uint8_t)(tid >> 8);
        rsp[2] = (uint8_t)(tid & 0xFF);
        rsp[3] = 0x00;
        rsp[4] = 0x09; /* Param length = 9 */
        rsp[5] = 0x00;
        rsp[6] = 0x01; /* TotalServiceRecordCount = 1 */
        rsp[7] = 0x00;
        rsp[8] = 0x01; /* CurrentServiceRecordCount = 1 */
        rsp[9] = (uint8_t)(handle >> 24);
        rsp[10] = (uint8_t)(handle >> 16);
        rsp[11] = (uint8_t)(handle >> 8);
        rsp[12] = (uint8_t)handle;
        rsp[13] = 0x00; /* ContinuationState = 0 */
        l2cap_send_pdu(cid_sdp_remote, rsp, 14);
    }
    else if (pdu_id == 0x04) /* SDP_ServiceAttributeRequest */
    {
        if (len >= 9) {
            uint32_t handle = ((uint32_t)pdu[5] << 24) |
                              ((uint32_t)pdu[6] << 16) |
                              ((uint32_t)pdu[7] << 8) | pdu[8];
            avrcp = handle == 0x00010002;
            record = avrcp ?
                     (bt_receiver_mode ? sdp_attr_avrcp_controller :
                                         sdp_attr_avrcp_target) :
                     (bt_receiver_mode ? sdp_attr_a2dp_sink :
                                         sdp_attr_a2dp_source);
            record_len = avrcp ? sizeof(sdp_attr_avrcp_target) :
                                 sizeof(sdp_attr_a2dp_source);
        }
        uint16_t attr_len = record_len;
        uint16_t param_len = 2 + attr_len + 1;
        rsp[0] = 0x05; /* SDP_ServiceAttributeResponse */
        rsp[1] = (uint8_t)(tid >> 8);
        rsp[2] = (uint8_t)(tid & 0xFF);
        rsp[3] = (uint8_t)(param_len >> 8);
        rsp[4] = (uint8_t)(param_len & 0xFF);
        rsp[5] = (uint8_t)(attr_len >> 8);
        rsp[6] = (uint8_t)(attr_len & 0xFF);
        memcpy(&rsp[7], record, attr_len);
        rsp[7 + attr_len] = 0x00; /* ContinuationState = 0 */
        l2cap_send_pdu(cid_sdp_remote, rsp, 5 + param_len);
    }
    else if (pdu_id == 0x06) /* SDP_ServiceSearchAttributeRequest */
    {
        uint16_t seq_len = 2 + record_len;
        uint16_t param_len = 2 + seq_len + 1;
        rsp[0] = 0x07; /* SDP_ServiceSearchAttributeResponse */
        rsp[1] = (uint8_t)(tid >> 8);
        rsp[2] = (uint8_t)(tid & 0xFF);
        rsp[3] = (uint8_t)(param_len >> 8);
        rsp[4] = (uint8_t)(param_len & 0xFF);
        rsp[5] = (uint8_t)(seq_len >> 8);
        rsp[6] = (uint8_t)(seq_len & 0xFF);
        rsp[7] = 0x35; /* Data Element Sequence */
        rsp[8] = (uint8_t)record_len;
        memcpy(&rsp[9], record, record_len);
        rsp[9 + record_len] = 0x00; /* ContinuationState = 0 */
        l2cap_send_pdu(cid_sdp_remote, rsp, 5 + param_len);
    }
}

/* ============================================================================
 * AVDTP Signaling + Media Setup (PSM 0x0019)
 * ============================================================================ */
static void avdtp_send_cmd(uint8_t sig_id, const void *params, uint16_t plen)
{
    if (cid_avdtp_sig_remote == 0)
        return;
    uint8_t buf[64];
    buf[0] = (uint8_t)(((avdtp_tx_label++ & 0x0F) << 4) | 0x00); /* Single packet, Command (0x00) */
    buf[1] = sig_id & 0x3F;
    if (plen > 0 && params)
        memcpy(&buf[2], params, plen);
    l2cap_send_pdu(cid_avdtp_sig_remote, buf, 2 + plen);
}

static void avdtp_send_accept(uint8_t rx_hdr, uint8_t sig_id, const void *params, uint16_t plen)
{
    if (cid_avdtp_sig_remote == 0)
        return;
    uint8_t buf[64];
    buf[0] = (uint8_t)((rx_hdr & 0xF0) | 0x02); /* Single packet, Response Accept (0x02) */
    buf[1] = sig_id & 0x3F;
    if (plen > 0 && params)
        memcpy(&buf[2], params, plen);
    l2cap_send_pdu(cid_avdtp_sig_remote, buf, 2 + plen);
}

static void avdtp_send_sbc_configuration(uint8_t seid, uint8_t sup_o0, uint8_t sup_o1,
                                         uint8_t min_bp, uint8_t max_bp, bool allow_xq)
{
    /* Prefer 44.1 kHz (0x20) to match standard audio without linear resampling; fallback to 48 kHz */
    uint8_t freq = (sup_o0 & 0x20) ? 0x20 :
                   (sup_o0 & 0x10) ? 0x10 :
                   (sup_o0 & 0x40) ? 0x40 : 0x80;
    uint8_t channel_mode = (sup_o0 & 0x01) ? 0x01 :
                           (sup_o0 & 0x02) ? 0x02 :
                           (sup_o0 & 0x04) ? 0x04 :
                           (sup_o0 & 0x08) ? 0x08 : 0;
    uint8_t blocks = (sup_o1 & 0x10) ? 0x10 :
                     (sup_o1 & 0x20) ? 0x20 :
                     (sup_o1 & 0x40) ? 0x40 :
                     (sup_o1 & 0x80) ? 0x80 : 0;
    uint8_t subbands = (sup_o1 & 0x04) ? 0x04 :
                       (sup_o1 & 0x08) ? 0x08 : 0;
    uint8_t allocation = (sup_o1 & 0x01) ? 0x01 :
                         (sup_o1 & 0x02) ? 0x02 : 0;

    remote_seid = seid;
    sbc_remote_min_bitpool = min_bp;
    sbc_remote_max_bitpool = max_bp;
    sbc_remote_octet0 = sup_o0;
    sbc_remote_octet1 = sup_o1;

    sbc_is_xq = false;
    sbc_cfg_octet0 = freq | channel_mode;
    sbc_bitpool = max_bp > 53 ? 53 : max_bp;
    if (sbc_bitpool < min_bp)
        sbc_bitpool = min_bp;
    sbc_cfg_octet1 = blocks | subbands | allocation;

    if (allow_xq && (sup_o0 & 0x04) && min_bp <= 38 && max_bp >= 38) {
        sbc_is_xq = true;
        sbc_cfg_octet0 = freq | 0x04; /* Dual Channel */
        sbc_bitpool = 38;
        a2dp_active_codec = INNI_BT_CODEC_SBC_XQ;
        bt_log("Negotiating SBC XQ (Dual Channel, high-bitpool)\n");
    } else {
        a2dp_active_codec = INNI_BT_CODEC_SBC;
        bt_log("Negotiating standard SBC\n");
    }

    reinit_a2dp_encoder();

    uint8_t set_cfg[12] = {
        (uint8_t)(remote_seid << 2), /* ACP SEID */
        (1 << 2),                    /* INT SEID = 1 */
        0x01, 0x00,                  /* Media Transport */
        0x07, 0x06, 0x00, 0x00,      /* Media Codec: Audio, SBC */
        sbc_cfg_octet0,
        sbc_cfg_octet1,
        min_bp,
        sbc_bitpool
    };
    avdtp_send_cmd(AVDTP_SET_CONFIGURATION, set_cfg, sizeof(set_cfg));
}

static bool avdtp_send_aac_configuration_mode(uint8_t seid, const uint8_t cap[6], bool use_vbr)
{
    uint8_t obj_type = (cap[0] & 0x80) ? 0x80 :
                       (cap[0] & 0x40) ? 0x40 : 0;
    if (!obj_type)
        return false;

    uint8_t sr1 = 0, sr2 = 0;
    unsigned long hz = 44100;
    if (cap[1] & 0x01) {
        sr1 = 0x01; /* 44.1 kHz */
        hz = 44100;
    } else if (cap[2] & 0x80) {
        sr2 = 0x80; /* 48 kHz */
        hz = 48000;
    } else {
        return false;
    }

    uint8_t ch_bit = (cap[2] & 0x04) ? 0x04 :
                     (cap[2] & 0x08) ? 0x08 : 0;
    if (!ch_bit)
        return false;

    uint32_t remote_br = ((uint32_t)(cap[3] & 0x7F) << 16) |
                         ((uint32_t)cap[4] << 8) |
                         (uint32_t)cap[5];
    uint32_t target_br = 256000; /* Match iOS A2DP AAC 256 kbps cap for reliable MTU & CPU fit */
    if (remote_br > 0 && remote_br < target_br)
        target_br = remote_br;
    if (target_br < 64000)
        target_br = 64000;

    bool remote_vbr = (cap[3] & 0x80) != 0;
    bool vbr = use_vbr && remote_vbr;

    remote_seid = seid;
    a2dp_active_codec = INNI_BT_CODEC_AAC;
    aac_sample_rate_hz = hz;
    aac_channels = (ch_bit == 0x04) ? 2 : 1;
    aac_bitrate = target_br;
    aac_vbr = vbr;

    aac_cfg_caps[0] = obj_type;
    aac_cfg_caps[1] = sr1;
    aac_cfg_caps[2] = (uint8_t)(sr2 | ch_bit);
    aac_cfg_caps[3] = (uint8_t)((vbr ? 0x80 : 0x00) | ((target_br >> 16) & 0x7F));
    aac_cfg_caps[4] = (uint8_t)((target_br >> 8) & 0xFF);
    aac_cfg_caps[5] = (uint8_t)(target_br & 0xFF);

    char msg[96];
    snprintf(msg, sizeof(msg), "Negotiating A2DP MPEG-2,4 AAC (%s %u bps, %lu Hz, afterburner=1)\n",
             vbr ? "VBR" : "CBR", (unsigned)target_br, hz);
    bt_log(msg);
    reinit_a2dp_encoder();

    uint8_t set_cfg[14] = {
        (uint8_t)(remote_seid << 2), /* ACP SEID */
        (2 << 2),                    /* INT SEID = 2 (AAC Source) */
        0x01, 0x00,                  /* Media Transport */
        0x07, 0x08, 0x00, 0x02,      /* Media Codec: Audio, MPEG-2,4 AAC */
        aac_cfg_caps[0], aac_cfg_caps[1], aac_cfg_caps[2],
        aac_cfg_caps[3], aac_cfg_caps[4], aac_cfg_caps[5]
    };
    avdtp_send_cmd(AVDTP_SET_CONFIGURATION, set_cfg, sizeof(set_cfg));
    return true;
}

static bool avdtp_send_aac_configuration(uint8_t seid, const uint8_t cap[6])
{
    /* Prefer CBR first; fall back to VBR if remote rejects CBR */
    return avdtp_send_aac_configuration_mode(seid, cap, false);
}

static void avdtp_configure_best_endpoint(void)
{
    if (avdtp_endpoint_configured)
        return;

    /* Always prefer AAC, then SBC-XQ, then SBC; ignore the stored device preference. */
    if (best_aac_seid != 0) {
        if (avdtp_send_aac_configuration(best_aac_seid, aac_remote_caps)) {
            avdtp_endpoint_configured = true;
            avdtp_cap_query_ms = 0;
            return;
        }
    }
    if (best_sbc_seid != 0) {
        avdtp_endpoint_configured = true;
        avdtp_cap_query_ms = 0;
        avdtp_send_sbc_configuration(best_sbc_seid, best_sbc_o0, best_sbc_o1,
                                     best_sbc_min_bp, best_sbc_max_bp, true);
        return;
    }
    avdtp_cap_query_ms = 0;
    bt_log("Remote endpoints do not expose valid SBC or AAC capabilities\n");
}

static bool avdtp_request_next_sink_capabilities(void)
{
    if (remote_sink_index >= remote_sink_count)
    {
        avdtp_configure_best_endpoint();
        return false;
    }

    remote_seid = remote_sink_seids[remote_sink_index++];
    avdtp_cap_query_ms = bt_monotonic_ms();
    uint8_t param[1] = { (uint8_t)(remote_seid << 2) };
    avdtp_send_cmd(AVDTP_GET_ALL_CAPABILITIES, param, sizeof(param));
    return true;
}

static void avdtp_reset_stream_state(bool reset_sig)
{
    if (!reset_sig && cid_avdtp_med_remote != 0 && acl_handle != 0xFFFF) {
        uint8_t dreq[4] = {
            (uint8_t)(cid_avdtp_med_remote & 0xFF), (uint8_t)(cid_avdtp_med_remote >> 8),
            (uint8_t)(CID_AVDTP_MED_LOCAL & 0xFF),  (uint8_t)(CID_AVDTP_MED_LOCAL >> 8)
        };
        l2cap_send_sig(L2CAP_DISCONN_REQ, l2cap_ident++, dreq, 4);
    }
    a2dp_streaming = false;
    a2dp_idle_suspended = false;
    a2dp_req_resume = false;
    avdtp_start_sent = false;
    avdtp_start_retries = 0;
    avdtp_start_ms = 0;
    avdtp_endpoint_configured = false;
    avdtp_discover_sent = false;
    avdtp_discover_retries = 0;
    avdtp_discover_ms = 0;
    avdtp_cap_query_ms = 0;
    avdtp_open_ms = 0;
    avdtp_opening_media = false;
    cid_avdtp_med_remote = 0;
    avdtp_med_local_conf_done = false;
    avdtp_med_remote_conf_done = false;
    if (reset_sig) {
        cid_avdtp_sig_remote = 0;
        avdtp_sig_conn_requested = false;
        avdtp_sig_conn_retries = 0;
        avdtp_sig_local_conf_done = false;
        avdtp_sig_remote_conf_done = false;
        avdtp_sig_ready_ms = 0;
        acl_connect_ms = bt_monotonic_ms();
    } else {
        avdtp_sig_ready_ms = bt_monotonic_ms();
    }
    if (acl_handle != 0xFFFF)
        bt_state = INNI_BT_STATE_CONNECTED;
    if (bt_receiver_mode)
        inni_audio_receiver_set_active(false, a2dp_sample_rate());
}

static void handle_avdtp_sig_pdu(const uint8_t *pdu, uint16_t len)
{
    if (len < 2)
        return;

    uint8_t hdr = pdu[0];
    uint8_t msg_type = hdr & 0x03;
    uint8_t sig_id = pdu[1] & 0x3F;

    if (msg_type == 0x00) /* Command from remote headphone (Acceptor role) */
    {
        switch (sig_id)
        {
            case AVDTP_DISCOVER: {
                if (bt_receiver_mode) {
                    uint8_t seps[2] = { (1 << 2), 0x08 }; /* SEID 1: SBC Sink */
                    avdtp_send_accept(hdr, sig_id, seps, 2);
                } else {
                    /* Always advertise AAC (SEID 2) first, then SBC (SEID 1). */
                    /* Advertise both AAC (SEID 2) and SBC (SEID 1) Source endpoints */
                    uint8_t seps[4] = {
                        (2 << 2), 0x00,
                        (1 << 2), 0x00
                    };
                    avdtp_send_accept(hdr, sig_id, seps, sizeof(seps));
                }
                break;
            }
            case AVDTP_GET_CAPABILITIES:
            case AVDTP_GET_ALL_CAPABILITIES: {
                uint8_t req_seid = (len >= 3) ? (pdu[2] >> 2) : 1;
                if (!bt_receiver_mode && req_seid == 2) {
                    /* Media Transport (0x01, len 0) + MPEG-2,4 AAC (0x07, len 8):
                     * AAC-LC (0x80), 44.1kHz (0x01) + 48kHz (0x80), Mono+Stereo (0x0C),
                     * VBR=1 + 256000 bps (0x03E800 -> 0x83, 0xE8, 0x00) */
                    uint8_t aac_caps[12] = {
                        0x01, 0x00,
                        0x07, 0x08, 0x00, 0x02,
                        0x80, 0x01, 0x8C, 0x83, 0xE8, 0x00
                    };
                    avdtp_send_accept(hdr, sig_id, aac_caps, sizeof(aac_caps));
                } else {
                    /* Media Transport (0x01, len 0) + Media Codec SBC (0x07, len 6: Audio, SBC, 44.1/48kHz all modes, 4..16 blocks, bitpool 2..53) */
                    uint8_t caps[10] = {
                        0x01, 0x00,
                        0x07, 0x06, 0x00, 0x00, 0x3F, 0xFF, 0x02, 0x35
                    };
                    avdtp_send_accept(hdr, sig_id, caps, sizeof(caps));
                }
                break;
            }
            case AVDTP_SET_CONFIGURATION: {
                avdtp_discover_sent = true;
                avdtp_endpoint_configured = true;
                avdtp_start_sent = false;
                /* Capture remote INT_SEID so Source-side AVDTP_START targets the right sink SEID */
                if (len >= 4 && (pdu[3] >> 2) > 0)
                    remote_seid = (uint8_t)(pdu[3] >> 2);
                a2dp_active_codec = INNI_BT_CODEC_SBC;
                /* Parse negotiated AAC or SBC configuration if present */
                for (int i = 4; i + 7 < len; i++) {
                    if (pdu[i] == 0x07 && pdu[i + 1] == 0x08 && pdu[i + 2] == 0x00 && pdu[i + 3] == 0x02 && i + 9 < len) {
                        const uint8_t *c = &pdu[i + 4];
                        a2dp_active_codec = INNI_BT_CODEC_AAC;
                        memcpy(aac_cfg_caps, c, 6);
                        aac_sample_rate_hz = (c[2] & 0x80) ? 48000 : 44100;
                        aac_channels = (c[2] & 0x04) ? 2 : 1;
                        uint32_t br = ((uint32_t)(c[3] & 0x7F) << 16) | ((uint32_t)c[4] << 8) | (uint32_t)c[5];
                        if (br == 0 || br > 256000) br = 256000;
                        if (br < 64000) br = 64000;
                        aac_bitrate = br;
                        aac_vbr = (c[3] & 0x80) != 0;
                        bt_log("Configured A2DP MPEG-2,4 AAC (remote initiated)\n");
                        break;
                    } else if (pdu[i] == 0x07 && pdu[i + 1] == 0x06 && pdu[i + 2] == 0x00 && pdu[i + 3] == 0x00) {
                        a2dp_active_codec = INNI_BT_CODEC_SBC;
                        sbc_cfg_octet0 = pdu[i + 4];
                        sbc_cfg_octet1 = pdu[i + 5];
                        sbc_remote_min_bitpool = pdu[i + 6];
                        uint8_t max_bp = pdu[i + 7];
                        sbc_remote_max_bitpool = max_bp;
                        sbc_bitpool = max_bp;
                        sbc_is_xq = ((sbc_cfg_octet0 & 0x04) != 0 && sbc_bitpool >= 38);
                        break;
                    }
                }
                reinit_a2dp_encoder();
                avdtp_send_accept(hdr, sig_id, NULL, 0);
                break;
            }
            case AVDTP_OPEN:
                avdtp_open_ms = bt_monotonic_ms();
                avdtp_start_sent = false;
                avdtp_send_accept(hdr, sig_id, NULL, 0);
                break;
            case AVDTP_START: {
                bool was_streaming = a2dp_streaming;
                if (in_sniff_mode && acl_handle != 0xFFFF) {
                    in_sniff_mode = false;
                    uint8_t exit_sniff[2] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8) };
                    hci_send_cmd(0x0804, exit_sniff, 2); /* HCI_Exit_Sniff_Mode */
                }
                reinit_a2dp_encoder();
                avdtp_send_accept(hdr, sig_id, NULL, 0);
                a2dp_streaming = true;
                a2dp_idle_suspended = false;
                a2dp_req_resume = false;
                avdtp_start_retries = 0;
                bt_state = INNI_BT_STATE_STREAMING;
                bt_log("A2DP STREAMING STARTED (remote initiated)\n");
                bt_enter_streaming_power_save();
                if (!was_streaming && !bt_receiver_mode) {
                    inni_bt_audio_connect_hook();
                }
                if (bt_receiver_mode)
                    inni_audio_receiver_set_active(true, a2dp_sample_rate());
                break;
            }
            case AVDTP_SUSPEND:
                avdtp_send_accept(hdr, sig_id, NULL, 0);
                a2dp_streaming = false;
                avdtp_start_sent = false;
                avdtp_start_retries = 0;
                avdtp_start_ms = bt_monotonic_ms();
                bt_state = INNI_BT_STATE_CONNECTED;
                bt_log("A2DP SUSPENDED by remote; will auto-recover AVDTP_START\n");
                if (bt_receiver_mode)
                    inni_audio_receiver_set_active(false, a2dp_sample_rate());
                break;
            case AVDTP_CLOSE:
            case AVDTP_ABORT:
                avdtp_send_accept(hdr, sig_id, NULL, 0);
                bt_log("A2DP CLOSED/ABORTED by remote; resetting stream state for recovery\n");
                avdtp_reset_stream_state(false);
                break;
            case AVDTP_DELAYREPORT:
                avdtp_send_accept(hdr, sig_id, NULL, 0);
                break;
            default: {
                /* Reject unsupported command (msg_type = 0x03, error = 0x19 NOT_SUPPORTED_COMMAND) */
                uint8_t rej[3] = { (uint8_t)((hdr & 0xF0) | 0x03), sig_id, 0x19 };
                l2cap_send_pdu(cid_avdtp_sig_remote, rej, 3);
                break;
            }
        }
    }
    else if (msg_type == 0x02) /* Response Accept to our Initiator command */
    {
        switch (sig_id)
        {
            case AVDTP_DISCOVER: {
                remote_sink_count = 0;
                remote_sink_index = 0;
                best_sbc_seid = 0;
                best_aac_seid = 0;
                for (int i = 2; i + 1 < len; i += 2) {
                    uint8_t seid = pdu[i] >> 2;
                    bool in_use = (pdu[i] & 0x02) != 0;
                    bool is_sink = (pdu[i + 1] & 0x08) != 0;
                    uint8_t media_type = pdu[i + 1] >> 4;
                    if (!in_use && is_sink && media_type == 0 && seid > 0 &&
                        remote_sink_count < sizeof(remote_sink_seids))
                        remote_sink_seids[remote_sink_count++] = seid;
                }
                /* Fallback: some multipoint headsets report in_use on idle sink SEIDs */
                if (remote_sink_count == 0) {
                    for (int i = 2; i + 1 < len; i += 2) {
                        uint8_t seid = pdu[i] >> 2;
                        bool is_sink = (pdu[i + 1] & 0x08) != 0;
                        uint8_t media_type = pdu[i + 1] >> 4;
                        if (is_sink && media_type == 0 && seid > 0 &&
                            remote_sink_count < sizeof(remote_sink_seids))
                            remote_sink_seids[remote_sink_count++] = seid;
                    }
                }
                avdtp_request_next_sink_capabilities();
                break;
            }
            case AVDTP_GET_CAPABILITIES:
            case AVDTP_GET_ALL_CAPABILITIES: {
                uint8_t queried_seid = remote_seid;
                for (int i = 2; i + 3 < len; ) {
                    uint8_t cat = pdu[i];
                    uint8_t losc = pdu[i + 1];
                    if (i + 2 + losc > len)
                        break;
                    if (cat == 0x07 && losc == 6 &&
                        pdu[i + 2] == 0x00 && pdu[i + 3] == 0x00 && best_sbc_seid == 0) {
                        uint8_t sup_o0 = pdu[i + 4];
                        uint8_t sup_o1 = pdu[i + 5];
                        uint8_t min_bp = pdu[i + 6];
                        uint8_t max_bp = pdu[i + 7];
                        if (min_bp >= 2 && max_bp >= min_bp && max_bp <= 250 &&
                            (sup_o0 & 0xF0) && (sup_o0 & 0x0F) &&
                            (sup_o1 & 0xF0) && (sup_o1 & 0x0C) && (sup_o1 & 0x03)) {
                            best_sbc_seid = queried_seid;
                            best_sbc_o0 = sup_o0;
                            best_sbc_o1 = sup_o1;
                            best_sbc_min_bp = min_bp;
                            best_sbc_max_bp = max_bp;
                        }
                    } else if (cat == 0x07 && losc == 8 &&
                               pdu[i + 2] == 0x00 && pdu[i + 3] == 0x02 && best_aac_seid == 0) {
                        const uint8_t *ac = &pdu[i + 4];
                        if ((ac[0] & 0xC0) &&
                            ((ac[1] & 0x01) || (ac[2] & 0x80)) &&
                            (ac[2] & 0x0C)) {
                            best_aac_seid = queried_seid;
                            memcpy(aac_remote_caps, ac, 6);
                        }
                    }
                    i += 2 + losc;
                }
                /* Query sinks until both AAC and the SBC fallback are known. */
                if (best_aac_seid != 0 && best_sbc_seid != 0) {
                    avdtp_configure_best_endpoint();
                } else {
                    avdtp_request_next_sink_capabilities();
                }
                break;
            }
            case AVDTP_SET_CONFIGURATION: {
                avdtp_discover_sent = true;
                uint8_t open_param[1] = { (uint8_t)(remote_seid << 2) };
                avdtp_send_cmd(AVDTP_OPEN, open_param, 1);
                break;
            }
            case AVDTP_OPEN: {
                /* Open second L2CAP channel on PSM 0x0019 for AVDTP Media Transport */
                avdtp_opening_media = true;
                avdtp_med_local_conf_done = false;
                avdtp_med_remote_conf_done = false;
                l2cap_send_conn_req(PSM_AVDTP, CID_AVDTP_MED_LOCAL);
                break;
            }
            case AVDTP_START: {
                bool was_streaming = a2dp_streaming;
                if (in_sniff_mode && acl_handle != 0xFFFF) {
                    in_sniff_mode = false;
                    uint8_t exit_sniff[2] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8) };
                    hci_send_cmd(0x0804, exit_sniff, 2); /* HCI_Exit_Sniff_Mode */
                }
                reinit_a2dp_encoder();
                a2dp_streaming = true;
                a2dp_idle_suspended = false;
                a2dp_req_resume = false;
                avdtp_start_retries = 0;
                bt_state = INNI_BT_STATE_STREAMING;
                bt_log("A2DP STREAMING STARTED (local initiated)\n");
                bt_enter_streaming_power_save();
                if (!was_streaming) {
                    inni_bt_audio_connect_hook();
                }
                break;
            }
            default:
                break;
        }
    }
    else if (msg_type == 0x03 || msg_type == 0x01) /* Response Reject or General Reject */
    {
        if (sig_id == AVDTP_DISCOVER) {
            bt_log("AVDTP_DISCOVER rejected by remote; scheduling retry\n");
            avdtp_discover_sent = false;
            avdtp_sig_ready_ms = bt_monotonic_ms();
        } else if (sig_id == AVDTP_OPEN) {
            bt_log("AVDTP_OPEN rejected by remote; resetting endpoint discovery\n");
            avdtp_reset_stream_state(false);
        } else if (sig_id == AVDTP_START) {
            uint8_t err = (len >= 3) ? pdu[2] : 0;
            char msg[128];
            snprintf(msg, sizeof(msg), "AVDTP_START rejected by remote (err=0x%02X, retries=%d)\n",
                     err, avdtp_start_retries);
            bt_log(msg);
            if (err == 0x31 || err == 0x13 || avdtp_start_retries >= 3) {
                /* BAD_STATE / SEP_NOT_IN_USE (common after TWS earbud role switch):
                 * tear down stale media CID if needed and re-negotiate the stream. */
                avdtp_reset_stream_state(false);
            }
        } else if (sig_id == AVDTP_GET_ALL_CAPABILITIES && remote_seid != 0) {
            uint8_t param[1] = { (uint8_t)(remote_seid << 2) };
            avdtp_send_cmd(AVDTP_GET_CAPABILITIES, param, sizeof(param));
        } else if (sig_id == AVDTP_SET_CONFIGURATION) {
            bt_log("AVDTP_SET_CONFIGURATION rejected by remote\n");
            if (a2dp_active_codec == INNI_BT_CODEC_AAC && !aac_vbr &&
                best_aac_seid != 0 && (aac_remote_caps[3] & 0x80) != 0) {
                bt_log("AAC CBR rejected; falling back to AAC VBR\n");
                avdtp_send_aac_configuration_mode(best_aac_seid, aac_remote_caps, true);
            } else if (a2dp_active_codec == INNI_BT_CODEC_AAC && best_sbc_seid != 0) {
                bt_log("Falling back from AAC to SBC\n");
                avdtp_send_sbc_configuration(best_sbc_seid, best_sbc_o0, best_sbc_o1,
                                             best_sbc_min_bp, best_sbc_max_bp, true);
            } else if (sbc_is_xq && best_sbc_seid != 0) {
                /* Remote rejected SBC XQ: fallback to standard SBC Joint Stereo */
                bt_log("Falling back from SBC XQ to standard SBC (Joint Stereo)\n");
                avdtp_send_sbc_configuration(best_sbc_seid, best_sbc_o0, best_sbc_o1,
                                             best_sbc_min_bp, best_sbc_max_bp, false);
            } else {
                bt_log("All available A2DP endpoint configurations were rejected\n");
            }
        }
        else if (sig_id == AVDTP_GET_CAPABILITIES || sig_id == AVDTP_GET_ALL_CAPABILITIES)
        {
            avdtp_request_next_sink_capabilities();
        }
    }
}

static void send_avrcp_vendor_response(const uint8_t *request, uint8_t ctype,
                                      uint8_t pdu_id, const uint8_t *params,
                                      uint16_t params_len)
{
    uint8_t rsp[512];
    if (cid_avctp_remote == 0 || params_len > sizeof(rsp) - 13)
        return;

    rsp[0] = (uint8_t)((request[0] & 0xF0) | 0x02);
    rsp[1] = 0x11;
    rsp[2] = 0x0E;
    rsp[3] = ctype;
    rsp[4] = request[4];
    rsp[5] = 0x00;
    rsp[6] = 0x00;
    rsp[7] = 0x19;
    rsp[8] = 0x58;
    rsp[9] = pdu_id;
    rsp[10] = 0x00;
    rsp[11] = (uint8_t)(params_len >> 8);
    rsp[12] = (uint8_t)params_len;
    if (params_len > 0 && params)
        memcpy(&rsp[13], params, params_len);
    l2cap_send_pdu(cid_avctp_remote, rsp, (uint16_t)(13 + params_len));
}

static void request_receiver_metadata(void)
{
    if (!bt_receiver_mode || cid_avctp_remote == 0 ||
        receiver_metadata_request_pending)
        return;

    uint8_t request[42] = { 0 };
    receiver_metadata_request_label = avrcp_tx_label++ & 0x0F;
    request[0] = (uint8_t)(receiver_metadata_request_label << 4);
    request[1] = 0x11;
    request[2] = 0x0E;
    request[3] = 0x00;
    request[4] = 0x48;
    request[5] = 0x00;
    request[6] = 0x00;
    request[7] = 0x19;
    request[8] = 0x58;
    request[9] = 0x20;
    request[10] = 0x00;
    request[11] = 0x00;
    request[12] = 0x1D;
    memset(&request[13], 0xFF, 8);
    request[21] = 5;
    request[22] = 0x00; request[23] = 0x00;
    request[24] = 0x00; request[25] = 0x01; /* Title */
    request[26] = 0x00; request[27] = 0x00;
    request[28] = 0x00; request[29] = 0x02; /* Artist */
    request[30] = 0x00; request[31] = 0x00;
    request[32] = 0x00; request[33] = 0x03; /* Album */
    request[34] = 0x00; request[35] = 0x00;
    request[36] = 0x00; request[37] = 0x07; /* Playing Time (ms) */
    request[38] = 0x00; request[39] = 0x00;
    request[40] = 0x00; request[41] = 0x08; /* Cover Art Handle */

    if (l2cap_send_pdu(cid_avctp_remote, request, sizeof(request)) >= 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        receiver_metadata_request_pending = true;
        last_receiver_metadata_query_ms = (uint32_t)(now.tv_sec * 1000 +
                                                     now.tv_nsec / 1000000);
    }
}

static void request_receiver_play_status(void)
{
    if (!bt_receiver_mode || cid_avctp_remote == 0 ||
        receiver_play_status_request_pending)
        return;

    uint8_t request[13] = {
        0, 0x11, 0x0E, 0x00, 0x48, 0x00, 0x00, 0x19, 0x58,
        0x30, 0x00, 0x00, 0x00
    };
    receiver_play_status_request_label = avrcp_tx_label++ & 0x0F;
    request[0] = (uint8_t)(receiver_play_status_request_label << 4);
    if (l2cap_send_pdu(cid_avctp_remote, request, sizeof(request)) >= 0) {
        receiver_play_status_request_pending = true;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        last_receiver_play_status_query_ms =
            (uint32_t)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
    }
}

static void receiver_send_obex_connect(void)
{
    static const uint8_t cover_art_target[16] = {
        0x71, 0x63, 0xDD, 0x54, 0x4A, 0x7E, 0x11, 0xE2,
        0xB4, 0x7C, 0x00, 0x25, 0x00, 0x9A, 0xA3, 0x26
    };
    uint8_t request[26] = {
        0x80, 0x00, 0x1A, 0x10, 0x00, 0x04, 0x00,
        0x46, 0x00, 0x13
    };
    memcpy(&request[10], cover_art_target, sizeof(cover_art_target));
    if (l2cap_send_pdu(cid_bip_remote, request, sizeof(request)) < 0)
        bt_log("Failed to send AVRCP cover-art OBEX connect\n");
    else
        receiver_art_connect_pending = true;
}

static void receiver_bip_try_connect(void)
{
    if (cid_bip_remote != 0 && bip_local_conf_done &&
        bip_remote_conf_done && !bip_obex_connected &&
        !receiver_art_connect_pending)
        receiver_send_obex_connect();
}

static void receiver_send_obex_get_thumbnail(void)
{
    static const char type[] = "x-bt/img-thm";
    uint8_t request[256];
    size_t offset = 3;

    request[0] = 0x83;
    if (receiver_art_has_connection_id) {
        request[offset++] = 0xCB;
        request[offset++] = (uint8_t)(receiver_art_connection_id >> 24);
        request[offset++] = (uint8_t)(receiver_art_connection_id >> 16);
        request[offset++] = (uint8_t)(receiver_art_connection_id >> 8);
        request[offset++] = (uint8_t)receiver_art_connection_id;
    }

    size_t type_len = sizeof(type);
    request[offset++] = 0x42;
    request[offset++] = (uint8_t)((type_len + 3) >> 8);
    request[offset++] = (uint8_t)(type_len + 3);
    memcpy(&request[offset], type, type_len);
    offset += type_len;

    size_t name_len = strlen(receiver_art_handle);
    size_t name_header_len = 3 + (name_len + 1) * 2;
    request[offset++] = 0x01;
    request[offset++] = (uint8_t)(name_header_len >> 8);
    request[offset++] = (uint8_t)name_header_len;
    for (size_t i = 0; i < name_len; i++) {
        request[offset++] = 0;
        request[offset++] = (uint8_t)receiver_art_handle[i];
    }
    request[offset++] = 0;
    request[offset++] = 0;

    request[1] = (uint8_t)(offset >> 8);
    request[2] = (uint8_t)offset;
    if (offset > sizeof(request) ||
        l2cap_send_pdu(cid_bip_remote, request, (uint16_t)offset) < 0)
        bt_log("Failed to request AVRCP cover-art thumbnail\n");
}

static void receiver_request_cover_art(const char *handle)
{
    if (!bt_receiver_mode || !handle || !handle[0] ||
        strlen(handle) >= sizeof(receiver_art_handle) ||
        strcmp(handle, receiver_art_handle) == 0)
        return;

    strcpy(receiver_art_handle, handle);
    receiver_art_data_size = 0;
    receiver_art_has_connection_id = false;
    receiver_art_connect_pending = false;

    if (cid_bip_remote != 0 && bip_obex_connected)
        receiver_send_obex_get_thumbnail();
    else if (cid_bip_remote == 0)
        l2cap_send_conn_req(PSM_BIP, CID_BIP_LOCAL);
}

static void receiver_save_cover_art(void)
{
    static const char temp_path[] =
        "/mnt/sdcard/.rockbox/albumart/bt-receiver.jpg.tmp";
    if (receiver_art_data_size < 4 ||
        receiver_art_data[0] != 0xFF || receiver_art_data[1] != 0xD8) {
        bt_log("AVRCP cover-art thumbnail is not a JPEG image\n");
        receiver_art_data_size = 0;
        return;
    }

    if (mkdir("/mnt/sdcard/.rockbox/albumart", 0777) < 0 && errno != EEXIST) {
        bt_log("Failed to create AVRCP cover-art cache directory\n");
        receiver_art_data_size = 0;
        return;
    }

    int fd = open(temp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) {
        bt_log("Failed to open AVRCP cover-art cache file\n");
        receiver_art_data_size = 0;
        return;
    }

    size_t written = 0;
    while (written < receiver_art_data_size) {
        ssize_t result = write(fd, &receiver_art_data[written],
                               receiver_art_data_size - written);
        if (result > 0)
            written += (size_t)result;
        else if (result < 0 && errno == EINTR)
            continue;
        else
            break;
    }
    close(fd);

    if (written != receiver_art_data_size ||
        rename(temp_path, INNI_BT_RECEIVER_ART_PATH) < 0) {
        unlink(temp_path);
        bt_log("Failed to save AVRCP cover-art thumbnail\n");
        receiver_art_data_size = 0;
        return;
    }

    receiver_art_data_size = 0;
    pthread_mutex_lock(&bt_mtx);
    receiver_art_generation++;
    pthread_mutex_unlock(&bt_mtx);
}

static void handle_receiver_bip_pdu(const uint8_t *pdu, uint16_t len)
{
    if (len < 3)
        return;
    uint16_t packet_len = ((uint16_t)pdu[1] << 8) | pdu[2];
    if (packet_len < 3 || packet_len > len)
        return;

    uint8_t response = pdu[0];
    size_t offset = 3;
    if (response == 0xA0 && receiver_art_connect_pending) {
        if (packet_len < 7)
            return;
        receiver_art_connect_pending = false;
        offset = 7;
        while (offset < packet_len) {
            uint8_t id = pdu[offset];
            uint8_t kind = id & 0xC0;
            if (kind == 0x80) {
                if (packet_len - offset < 2)
                    break;
                offset += 2;
            } else if (kind == 0xC0) {
                if (packet_len - offset < 5)
                    break;
                if (id == 0xCB) {
                    receiver_art_connection_id =
                        ((uint32_t)pdu[offset + 1] << 24) |
                        ((uint32_t)pdu[offset + 2] << 16) |
                        ((uint32_t)pdu[offset + 3] << 8) |
                        pdu[offset + 4];
                    receiver_art_has_connection_id = true;
                }
                offset += 5;
            } else {
                if (packet_len - offset < 3)
                    break;
                uint16_t header_len = ((uint16_t)pdu[offset + 1] << 8) |
                                      pdu[offset + 2];
                if (header_len < 3 || header_len > packet_len - offset)
                    break;
                offset += header_len;
            }
        }
        bip_obex_connected = true;
        receiver_send_obex_get_thumbnail();
        return;
    }

    if (response != 0x90 && response != 0xA0) {
        bt_log("Phone rejected AVRCP cover-art request\n");
        receiver_art_data_size = 0;
        return;
    }

    while (offset < packet_len) {
        uint8_t id = pdu[offset];
        uint8_t kind = id & 0xC0;
        if (kind == 0x80) {
            if (packet_len - offset < 2)
                break;
            offset += 2;
        } else if (kind == 0x40 || kind == 0x00) {
            if (packet_len - offset < 3)
                break;
            uint16_t header_len = ((uint16_t)pdu[offset + 1] << 8) |
                                  pdu[offset + 2];
            if (header_len < 3 || header_len > packet_len - offset)
                break;
            size_t body_len = header_len - 3;
            if ((id == 0x48 || id == 0x49) && body_len > 0) {
                if (body_len > sizeof(receiver_art_data) -
                               receiver_art_data_size) {
                    bt_log("AVRCP cover-art thumbnail exceeds cache limit\n");
                    receiver_art_data_size = 0;
                    return;
                }
                memcpy(&receiver_art_data[receiver_art_data_size],
                       &pdu[offset + 3], body_len);
                receiver_art_data_size += body_len;
            }
            offset += header_len;
        } else {
            break;
        }
    }

    if (response == 0x90)
        receiver_send_obex_get_thumbnail();
    else if (receiver_art_data_size > 0)
        receiver_save_cover_art();
}

bool inni_bt_receiver_send_control(enum inni_bt_receiver_command command)
{
    if (!bt_receiver_mode || cid_avctp_remote == 0)
        return false;

    uint8_t op_id;
    switch (command)
    {
        case INNI_BT_RECEIVER_PLAY_PAUSE: {
            uint8_t status = inni_bt_receiver_get_play_status();
            bool is_playing = (status == 1 || status == 3 || status == 4) ||
                              (status == 0xFF && inni_bt_a2dp_is_streaming());
            op_id = is_playing ? 0x46 : 0x44;
            break;
        }
        case INNI_BT_RECEIVER_NEXT:
            op_id = 0x4B;
            break;
        case INNI_BT_RECEIVER_PREVIOUS:
            op_id = 0x4C;
            break;
        case INNI_BT_RECEIVER_SEEK_FORWARD:
            op_id = 0x49;
            break;
        case INNI_BT_RECEIVER_SEEK_BACKWARD:
            op_id = 0x48;
            break;
        default:
            return false;
    }

    uint8_t request[8] = {
        (uint8_t)((avrcp_tx_label++ & 0x0F) << 4),
        0x11, 0x0E, 0x00, 0x48, 0x7C, op_id, 0x00
    };
    if (l2cap_send_pdu(cid_avctp_remote, request, sizeof(request)) < 0)
    {
        bt_log("Failed to send AVRCP receiver control\n");
        return false;
    }

    request[0] = (uint8_t)((avrcp_tx_label++ & 0x0F) << 4);
    request[6] |= 0x80;
    if (l2cap_send_pdu(cid_avctp_remote, request, sizeof(request)) < 0)
    {
        bt_log("Failed to release AVRCP receiver control\n");
        return false;
    }

    /* Promptly re-query metadata and play status after user control */
    last_receiver_metadata_query_ms = 0;
    last_receiver_play_status_query_ms = 0;
    return true;
}

static void copy_receiver_attribute(char *out, size_t out_size,
                                    const uint8_t *text, size_t text_size)
{
    if (out_size == 0)
        return;
    if (text_size >= out_size)
        text_size = out_size - 1;
    memcpy(out, text, text_size);
    out[text_size] = '\0';
}

int inni_bt_get_active_device_volume(void)
{
    pthread_mutex_lock(&bt_mtx);
    int vol = -15;
    for (int i = 0; i < bt_num_devices; i++) {
        if (memcmp(bt_devices[i].bdaddr, active_bdaddr, 6) == 0) {
            int saved = bt_receiver_mode ? bt_devices[i].receiver_volume
                                         : bt_devices[i].volume;
            if (saved != INNI_BT_VOL_UNSET)
                vol = saved;
            break;
        }
    }
    pthread_mutex_unlock(&bt_mtx);
    return vol;
}

void inni_bt_store_active_volume(int vol)
{
    if (vol > 0)
        vol = 0;
    pthread_mutex_lock(&bt_mtx);
    for (int i = 0; i < bt_num_devices; i++) {
        if (memcmp(bt_devices[i].bdaddr, active_bdaddr, 6) == 0) {
            if (bt_receiver_mode)
                bt_devices[i].receiver_volume = vol;
            else
                bt_devices[i].volume = vol;
            save_paired_devices();
            break;
        }
    }
    pthread_mutex_unlock(&bt_mtx);
}

bool inni_bt_get_active_bdaddr(uint8_t out_bd[6])
{
    if (!out_bd)
        return false;
    bool ok = (acl_handle != 0xFFFF) ||
              (bt_state == INNI_BT_STATE_CONNECTED) ||
              (bt_state == INNI_BT_STATE_STREAMING);
    if (!ok)
        return false;
    pthread_mutex_lock(&bt_mtx);
    memcpy(out_bd, active_bdaddr, 6);
    pthread_mutex_unlock(&bt_mtx);
    return true;
}

int inni_bt_get_device_codec(const uint8_t bdaddr[6])
{
    int codec = INNI_BT_CODEC_SBC;
    if (!bdaddr)
        return codec;

    pthread_mutex_lock(&bt_mtx);
    for (int i = 0; i < bt_num_devices; i++) {
        if (memcmp(bt_devices[i].bdaddr, bdaddr, 6) == 0) {
            codec = sanitize_bt_codec(bt_devices[i].codec);
            break;
        }
    }
    pthread_mutex_unlock(&bt_mtx);
    return codec;
}

void inni_bt_set_device_codec(const uint8_t bdaddr[6], int codec)
{
    if (!bdaddr)
        return;

    uint8_t new_codec = (uint8_t)sanitize_bt_codec(codec);
    bool changed = false;

    pthread_mutex_lock(&bt_mtx);
    struct inni_bt_device *d = find_or_create_device(bdaddr);
    if (d && d->codec != new_codec) {
        d->codec = new_codec;
        changed = true;
        save_paired_devices();
    }
    pthread_mutex_unlock(&bt_mtx);

    /* If this device is currently connected, reconnect to renegotiate the new codec */
    if (changed && acl_handle != 0xFFFF && !bt_receiver_mode &&
        memcmp(active_bdaddr, bdaddr, 6) == 0) {
        memcpy(pending_switch_bdaddr, bdaddr, 6);
        pending_switch_connect = true;
        uint8_t disc[3] = {
            (uint8_t)(acl_handle & 0xFF),
            (uint8_t)(acl_handle >> 8),
            0x13
        };
        hci_send_cmd(0x0406, disc, sizeof(disc));
    }
}

static uint8_t default_bt_codec = INNI_BT_CODEC_SBC;

int inni_bt_get_active_device_codec(void)
{
    if (acl_handle != 0xFFFF)
        return inni_bt_get_device_codec(active_bdaddr);

    int codec = default_bt_codec;
    pthread_mutex_lock(&bt_mtx);
    for (int i = bt_num_devices - 1; i >= 0; i--) {
        if (bt_devices[i].paired) {
            codec = sanitize_bt_codec(bt_devices[i].codec);
            break;
        }
    }
    pthread_mutex_unlock(&bt_mtx);
    return codec;
}

void inni_bt_set_active_device_codec(int codec)
{
    default_bt_codec = (uint8_t)sanitize_bt_codec(codec);
    if (acl_handle != 0xFFFF) {
        inni_bt_set_device_codec(active_bdaddr, default_bt_codec);
        return;
    }

    uint8_t target_bd[6];
    bool found = false;
    pthread_mutex_lock(&bt_mtx);
    for (int i = bt_num_devices - 1; i >= 0; i--) {
        if (bt_devices[i].paired) {
            memcpy(target_bd, bt_devices[i].bdaddr, 6);
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&bt_mtx);

    if (found)
        inni_bt_set_device_codec(target_bd, default_bt_codec);
}

/* ============================================================================
 * AVRCP / AVCTP Handler (PSM 0x0017) - Headphone Media Buttons & Volume Sync
 * ============================================================================ */
static void avrcp_register_remote_volume_notify(void)
{
    if (bt_receiver_mode || cid_avctp_remote == 0)
        return;

    uint8_t label = avrcp_tx_label++ & 0x0F;
    avrcp_remote_vol_reg_label = label;
    avrcp_remote_vol_reg_sent = true;

    uint8_t req[18] = {
        (uint8_t)(label << 4), /* AVCTP Command */
        0x11, 0x0E,            /* PID: AVRCP */
        0x03,                  /* Ctype: NOTIFY */
        0x48,                  /* Subunit: Panel */
        0x00,                  /* Opcode: Vendor Dependent */
        0x00, 0x19, 0x58,      /* Bluetooth SIG Company ID */
        0x31,                  /* PDU ID: RegisterNotification */
        0x00,                  /* Packet Type: Single */
        0x00, 0x05,            /* Parameter Length: 5 */
        0x0D,                  /* Event ID: EVENT_VOLUME_CHANGED */
        0x00, 0x00, 0x00, 0x00 /* Playback interval (unused) */
    };
    l2cap_send_pdu(cid_avctp_remote, req, sizeof(req));
}

static bool avrcp_send_set_absolute_volume(uint8_t abs_vol)
{
    if (cid_avctp_remote == 0)
        return false;

    uint8_t label = avrcp_tx_label++ & 0x0F;
    uint8_t req[14] = {
        (uint8_t)(label << 4), /* AVCTP Command */
        0x11, 0x0E,            /* PID: AVRCP */
        0x00,                  /* Ctype: CONTROL */
        0x48,                  /* Subunit: Panel */
        0x00,                  /* Opcode: Vendor Dependent */
        0x00, 0x19, 0x58,      /* Bluetooth SIG Company ID */
        0x50,                  /* PDU ID: SetAbsoluteVolume */
        0x00,                  /* Packet Type: Single */
        0x00, 0x01,            /* Parameter Length: 1 */
        (uint8_t)(abs_vol & 0x7F)
    };
    l2cap_send_pdu(cid_avctp_remote, req, sizeof(req));
    return true;
}

static void handle_avctp_pdu(const uint8_t *pdu, uint16_t len)
{
    /* AVCTP header (3 bytes: tx_label|cr|pid_hi, pid_lo) + AVRCP Ctype, Subunit, Opcode(0x7C PassThrough), OpID, StateLen */
    if (len < 8 || cid_avctp_remote == 0)
        return;

    uint8_t avctp_hdr = pdu[0];
    if ((avctp_hdr & 0x02) != 0) {
        if (bt_receiver_mode && receiver_play_status_request_pending &&
            (avctp_hdr >> 4) == receiver_play_status_request_label &&
            len >= 22 && pdu[5] == 0x00 && pdu[9] == 0x30) {
            uint16_t params_len = ((uint16_t)pdu[11] << 8) | pdu[12];
            if (params_len >= 9 && len >= 22) {
                uint32_t song_len = ((uint32_t)pdu[13] << 24) |
                                    ((uint32_t)pdu[14] << 16) |
                                    ((uint32_t)pdu[15] << 8) |
                                    pdu[16];
                uint32_t song_pos = ((uint32_t)pdu[17] << 24) |
                                    ((uint32_t)pdu[18] << 16) |
                                    ((uint32_t)pdu[19] << 8) |
                                    pdu[20];
                pthread_mutex_lock(&bt_mtx);
                if (song_len != 0xFFFFFFFFu)
                    receiver_duration_ms = song_len;
                if (song_pos != 0xFFFFFFFFu)
                    receiver_position_ms = song_pos;
                else
                    receiver_position_ms = 0;
                receiver_play_status = pdu[21];
                pthread_mutex_unlock(&bt_mtx);
            }
            receiver_play_status_request_pending = false;
        } else if (bt_receiver_mode && receiver_metadata_request_pending &&
            (avctp_hdr >> 4) == receiver_metadata_request_label &&
            len >= 14 && pdu[5] == 0x00 && pdu[9] == 0x20) {
            uint16_t params_len = ((uint16_t)pdu[11] << 8) | pdu[12];
            size_t pos = 13;
            size_t end = pos + params_len;
            char new_title[sizeof(receiver_title)] = "";
            char new_artist[sizeof(receiver_artist)] = "";
            char new_album[sizeof(receiver_album)] = "";
            char cover_handle[sizeof(receiver_art_handle)] = "";
            uint32_t parsed_dur_ms = 0;
            bool parsed_any = false;
            if (end > len)
                end = len;
            if (pos < end) {
                uint8_t attr_count = pdu[pos++];
                for (uint8_t i = 0; i < attr_count && pos + 8 <= end; i++) {
                    uint32_t attr_id = ((uint32_t)pdu[pos] << 24) |
                                       ((uint32_t)pdu[pos + 1] << 16) |
                                       ((uint32_t)pdu[pos + 2] << 8) |
                                       pdu[pos + 3];
                    uint16_t charset = ((uint16_t)pdu[pos + 4] << 8) |
                                       pdu[pos + 5];
                    uint16_t text_len = ((uint16_t)pdu[pos + 6] << 8) |
                                        pdu[pos + 7];
                    pos += 8;
                    if (text_len > end - pos)
                        break;
                    /* Accept UTF-8 (0x006A), US-ASCII (0x0003), ISO-8859-1 (0x0004), or unspecified (0) */
                    if (charset == 0x006A || charset == 0x0003 ||
                        charset == 0x0004 || charset == 0x0000) {
                        if (attr_id == 1) {
                            copy_receiver_attribute(new_title,
                                                    sizeof(new_title),
                                                    &pdu[pos], text_len);
                            parsed_any = true;
                        } else if (attr_id == 2) {
                            copy_receiver_attribute(new_artist,
                                                    sizeof(new_artist),
                                                    &pdu[pos], text_len);
                            parsed_any = true;
                        } else if (attr_id == 3) {
                            copy_receiver_attribute(new_album,
                                                    sizeof(new_album),
                                                    &pdu[pos], text_len);
                            parsed_any = true;
                        } else if (attr_id == 7 && text_len > 0) {
                            char dur_buf[24];
                            copy_receiver_attribute(dur_buf, sizeof(dur_buf),
                                                    &pdu[pos], text_len);
                            unsigned long val = strtoul(dur_buf, NULL, 10);
                            if (val > 0 && val < 0xFFFFFFFFUL)
                                parsed_dur_ms = (uint32_t)val;
                        } else if (attr_id == 8) {
                            copy_receiver_attribute(cover_handle,
                                                    sizeof(cover_handle),
                                                    &pdu[pos], text_len);
                        }
                    }
                    pos += text_len;
                }
                if (parsed_any || attr_count > 0) {
                    pthread_mutex_lock(&bt_mtx);
                    /* Replace all three so missing artist/album on a new track clears stale values */
                    if (strcmp(receiver_title, new_title) != 0 ||
                        strcmp(receiver_artist, new_artist) != 0 ||
                        strcmp(receiver_album, new_album) != 0) {
                        copy_receiver_attribute(receiver_title,
                                                sizeof(receiver_title),
                                                (const uint8_t *)new_title, strlen(new_title));
                        copy_receiver_attribute(receiver_artist,
                                                sizeof(receiver_artist),
                                                (const uint8_t *)new_artist, strlen(new_artist));
                        copy_receiver_attribute(receiver_album,
                                                sizeof(receiver_album),
                                                (const uint8_t *)new_album, strlen(new_album));
                        if (parsed_dur_ms > 0)
                            receiver_duration_ms = parsed_dur_ms;
                    } else if (parsed_dur_ms > 0 && receiver_duration_ms == 0) {
                        receiver_duration_ms = parsed_dur_ms;
                    }
                    pthread_mutex_unlock(&bt_mtx);
                }
            }
            receiver_metadata_request_pending = false;
            if (cover_handle[0])
                receiver_request_cover_art(cover_handle);
        } else if (!bt_receiver_mode && avrcp_remote_vol_reg_sent &&
            len >= 15 && pdu[5] == 0x00 && pdu[9] == 0x31 && pdu[13] == 0x0D) {
            uint8_t ctype = pdu[3] & 0x0F;
            uint8_t vol = pdu[14] & 0x7F;
            if (ctype == 0x0F || ctype == 0x0D) { /* INTERIM or CHANGED */
                pthread_mutex_lock(&bt_mtx);
                bool newly_supported = !avrcp_remote_vol_supported;
                avrcp_remote_vol_supported = true;
                avrcp_abs_volume = vol;
                void (*vcb)(uint8_t) = bt_vol_cb;
                pthread_mutex_unlock(&bt_mtx);
                if (ctype == 0x0D || newly_supported) {
                    if (vcb)
                        vcb(vol);
                    if (ctype == 0x0D)
                        avrcp_register_remote_volume_notify();
                }
            }
        } else if (!bt_receiver_mode &&
            len >= 14 && pdu[5] == 0x00 && pdu[9] == 0x50) {
            uint8_t ctype = pdu[3] & 0x0F;
            if (ctype == 0x09) { /* ACCEPTED SetAbsoluteVolume */
                uint8_t vol = pdu[13] & 0x7F;
                pthread_mutex_lock(&bt_mtx);
                bool newly_supported = !avrcp_remote_vol_supported;
                avrcp_remote_vol_supported = true;
                avrcp_abs_volume = vol;
                void (*vcb)(uint8_t) = bt_vol_cb;
                pthread_mutex_unlock(&bt_mtx);
                if (newly_supported && vcb)
                    vcb(vol);
            }
        }
        return; /* Ignore responses, only handle commands (C/R bit = 0) */
    }

    uint8_t opcode = pdu[5];
    if (opcode == 0x7C) /* PASS THROUGH */
    {
        uint8_t op_id = pdu[6] & 0x7F;
        bool released = (pdu[6] & 0x80) != 0;

        /* Send AVRCP Accepted (0x09) response */
        uint8_t rsp[8];
        memcpy(rsp, pdu, 8);
        rsp[0] = (uint8_t)(avctp_hdr | 0x02); /* AVCTP Response bit */
        rsp[3] = 0x09;                        /* AVRCP Response: ACCEPTED */
        l2cap_send_pdu(cid_avctp_remote, rsp, 8);

        if (!released && !bt_receiver_mode) {
            if (bt_cbs.on_avrcp_passthrough)
                bt_cbs.on_avrcp_passthrough(op_id);
        }
    }
    else if (opcode == 0x00 && len >= 10) /* AVRCP vendor-dependent metadata */
    {
        uint8_t pdu_id = pdu[9];
        if (pdu_id == 0x10 && len >= 14) /* GetCapabilities */
        {
            uint8_t params[8];
            uint16_t params_len;
            if (pdu[13] == 0x03) { /* EVENTS_SUPPORTED */
                params[0] = 0x03;
                params[1] = 0x04; /* 4 supported events */
                params[2] = 0x01; /* EVENT_PLAYBACK_STATUS_CHANGED */
                params[3] = 0x02; /* EVENT_TRACK_CHANGED */
                params[4] = 0x05; /* EVENT_PLAYBACK_POS_CHANGED */
                params[5] = 0x0D; /* EVENT_VOLUME_CHANGED */
                params_len = 6;
            } else { /* COMPANY_ID (0x02) */
                params[0] = 0x02;
                params[1] = 0x01; /* 1 company ID */
                params[2] = 0x00;
                params[3] = 0x19;
                params[4] = 0x58;
                params_len = 5;
            }
            send_avrcp_vendor_response(pdu, 0x0C, pdu_id, params,
                                       params_len);
        }
        else if (pdu_id == 0x31 && len >= 14) /* RegisterNotification */
        {
            uint8_t event_id = pdu[13];
            if (event_id == 0x01) /* EVENT_PLAYBACK_STATUS_CHANGED */
            {
                avrcp_play_notify_label = avctp_hdr >> 4;
                avrcp_play_notify_subunit = pdu[4];
                avrcp_play_notify_pending = true;

                uint8_t rsp[15] = {
                    (uint8_t)(avctp_hdr | 0x02),
                    0x11, 0x0E, 0x0F, pdu[4], 0x00,
                    0x00, 0x19, 0x58, 0x31, 0x00,
                    0x00, 0x02, 0x01, avrcp_play_status
                };
                l2cap_send_pdu(cid_avctp_remote, rsp, sizeof(rsp));
            }
            else if (event_id == 0x02) /* EVENT_TRACK_CHANGED */
            {
                avrcp_track_notify_label = avctp_hdr >> 4;
                avrcp_track_notify_subunit = pdu[4];
                avrcp_track_notify_pending = true;

                uint8_t params[9] = { 0x02 };
                uint8_t request[5] = { 0 };
                request[0] = avctp_hdr;
                request[4] = pdu[4];
                pthread_mutex_lock(&bt_mtx);
                uint64_t uid = avrcp_track_uid;
                pthread_mutex_unlock(&bt_mtx);
                for (int i = 0; i < 8; i++)
                    params[1 + i] = (uint8_t)(uid >> (56 - i * 8));
                send_avrcp_vendor_response(request, 0x0F, 0x31, params,
                                           sizeof(params));
            }
            else if (event_id == 0x05) /* EVENT_PLAYBACK_POS_CHANGED */
            {
                avrcp_pos_notify_label = avctp_hdr >> 4;
                avrcp_pos_notify_subunit = pdu[4];
                avrcp_pos_notify_pending = true;
                pthread_mutex_lock(&bt_mtx);
                uint32_t pos = avrcp_position_ms;
                avrcp_last_notified_pos_ms = pos;
                pthread_mutex_unlock(&bt_mtx);
                uint8_t params[5] = {
                    0x05,
                    (uint8_t)(pos >> 24), (uint8_t)(pos >> 16),
                    (uint8_t)(pos >> 8),  (uint8_t)pos
                };
                send_avrcp_vendor_response(pdu, 0x0F, 0x31, params, sizeof(params));
            }
            else if (event_id == 0x0D) /* EVENT_VOLUME_CHANGED */
            {
                avrcp_vol_notify_label = avctp_hdr >> 4;
                avrcp_vol_notify_subunit = pdu[4];
                avrcp_vol_notify_pending = true;
                pthread_mutex_lock(&bt_mtx);
                uint8_t vol = avrcp_abs_volume & 0x7F;
                pthread_mutex_unlock(&bt_mtx);
                uint8_t params[2] = { 0x0D, vol };
                send_avrcp_vendor_response(pdu, 0x0F, 0x31, params, sizeof(params));
            }
            else
            {
                uint8_t err[1] = { 0x01 }; /* Invalid parameter */
                send_avrcp_vendor_response(pdu, 0x0A, 0x31, err, sizeof(err));
            }
        }
        else if (pdu_id == 0x50 && len >= 14) /* SetAbsoluteVolume */
        {
            uint8_t vol = pdu[13] & 0x7F;
            pthread_mutex_lock(&bt_mtx);
            avrcp_remote_vol_supported = true;
            avrcp_abs_volume = vol;
            void (*vcb)(uint8_t) = bt_vol_cb;
            pthread_mutex_unlock(&bt_mtx);
            uint8_t params[1] = { vol };
            send_avrcp_vendor_response(pdu, 0x09, 0x50, params, sizeof(params));
            if (vcb)
                vcb(vol);
        }
        else if (pdu_id == 0x20 && len >= 22) /* GetElementAttributes */
        {
            char title[sizeof(avrcp_title)];
            char artist[sizeof(avrcp_artist)];
            char album[sizeof(avrcp_album)];
            char dur_str[24];
            pthread_mutex_lock(&bt_mtx);
            memcpy(title, avrcp_title, sizeof(title));
            memcpy(artist, avrcp_artist, sizeof(artist));
            memcpy(album, avrcp_album, sizeof(album));
            snprintf(dur_str, sizeof(dur_str), "%u", (unsigned)avrcp_duration_ms);
            pthread_mutex_unlock(&bt_mtx);

            static const uint32_t all_attrs[] = { 1, 2, 3, 7 };
            const uint8_t requested = pdu[21];
            size_t attr_count = requested ? requested :
                                sizeof(all_attrs) / sizeof(all_attrs[0]);
            size_t available = (len - 22) / 4;
            if (requested && attr_count > available)
                attr_count = available;

            uint8_t params[480];
            size_t params_len = 1;
            uint8_t returned = 0;
            for (size_t i = 0; i < attr_count; i++)
            {
                uint32_t attr = requested ?
                    ((uint32_t)pdu[22 + i * 4] << 24) |
                    ((uint32_t)pdu[23 + i * 4] << 16) |
                    ((uint32_t)pdu[24 + i * 4] << 8) |
                    pdu[25 + i * 4] : all_attrs[i];
                const char *text = attr == 1 ? title :
                                   attr == 2 ? artist :
                                   attr == 3 ? album :
                                   attr == 7 ? dur_str : NULL;
                if (!text || params_len + 8 + strlen(text) > sizeof(params))
                    continue;

                size_t text_len = strlen(text);
                params[params_len++] = (uint8_t)(attr >> 24);
                params[params_len++] = (uint8_t)(attr >> 16);
                params[params_len++] = (uint8_t)(attr >> 8);
                params[params_len++] = (uint8_t)attr;
                params[params_len++] = 0x00;
                params[params_len++] = 0x6A; /* UTF-8 */
                params[params_len++] = (uint8_t)(text_len >> 8);
                params[params_len++] = (uint8_t)text_len;
                memcpy(&params[params_len], text, text_len);
                params_len += text_len;
                returned++;
            }
            params[0] = returned;
            send_avrcp_vendor_response(pdu, 0x0C, pdu_id, params,
                                       (uint16_t)params_len);
        }
        else if (pdu_id == 0x30 && len >= 13) /* GetPlayStatus */
        {
            uint8_t params[9];
            pthread_mutex_lock(&bt_mtx);
            uint32_t duration = avrcp_duration_ms;
            uint32_t position = avrcp_position_ms;
            uint8_t status = avrcp_play_status;
            pthread_mutex_unlock(&bt_mtx);
            params[0] = (uint8_t)(duration >> 24);
            params[1] = (uint8_t)(duration >> 16);
            params[2] = (uint8_t)(duration >> 8);
            params[3] = (uint8_t)duration;
            params[4] = (uint8_t)(position >> 24);
            params[5] = (uint8_t)(position >> 16);
            params[6] = (uint8_t)(position >> 8);
            params[7] = (uint8_t)position;
            params[8] = status;
            send_avrcp_vendor_response(pdu, 0x0C, pdu_id, params,
                                       sizeof(params));
        }
    }
}

/* ============================================================================
 * L2CAP Signaling & Channel Multiplexer
 * ============================================================================ */
static void check_avdtp_channels_ready(void)
{
    if (avdtp_sig_local_conf_done && avdtp_sig_remote_conf_done && !avdtp_discover_sent) {
        if (avdtp_initiator) {
            avdtp_discover_sent = true;
            avdtp_send_cmd(AVDTP_DISCOVER, NULL, 0);
        } else if (avdtp_sig_ready_ms == 0) {
            avdtp_sig_ready_ms = bt_monotonic_ms();
        }
    }
    if (avdtp_med_local_conf_done && avdtp_med_remote_conf_done && !a2dp_streaming) {
        if ((!bt_receiver_mode && !avdtp_start_sent) || avdtp_initiator || avdtp_opening_media) {
            avdtp_opening_media = false;
            avdtp_start_sent = true;
            uint8_t start_param[1] = { (uint8_t)(remote_seid << 2) };
            avdtp_send_cmd(AVDTP_START, start_param, 1);
        }
    }
}

static void handle_l2cap_sig(const uint8_t *sig, uint16_t len)
{
    uint16_t off = 0;
    while (off + 4 <= len)
    {
        uint8_t code = sig[off];
        uint8_t ident = sig[off + 1];
        uint16_t clen = (uint16_t)sig[off + 2] | ((uint16_t)sig[off + 3] << 8);
        const uint8_t *d = &sig[off + 4];
        if (off + 4 + clen > len)
            break;

        switch (code)
        {
            case L2CAP_CONN_REQ: {
                if (clen >= 4) {
                    uint16_t psm  = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
                    uint16_t scid = (uint16_t)d[2] | ((uint16_t)d[3] << 8);
                    uint16_t dcid = 0;
                    uint16_t result = 0x0002; /* PSM not supported */

                    if (psm == PSM_SDP) {
                        dcid = CID_SDP_LOCAL;
                        cid_sdp_remote = scid;
                        result = 0;
                    } else if (psm == PSM_AVDTP) {
                        if (cid_avdtp_sig_remote == 0) {
                            dcid = CID_AVDTP_SIG_LOCAL;
                            cid_avdtp_sig_remote = scid;
                            avdtp_sig_conn_requested = true;
                            avdtp_sig_local_conf_done = false;
                            avdtp_sig_remote_conf_done = false;
                            result = 0;
                        } else {
                            dcid = CID_AVDTP_MED_LOCAL;
                            cid_avdtp_med_remote = scid;
                            avdtp_med_local_conf_done = false;
                            avdtp_med_remote_conf_done = false;
                            result = 0;
                        }
                    } else if (psm == PSM_AVCTP) {
                        dcid = CID_AVCTP_LOCAL;
                        cid_avctp_remote = scid;
                        avctp_local_conf_done = false;
                        avctp_remote_conf_done = false;
                        avctp_conn_requested = true;
                        result = 0;
                    } else if (psm == PSM_BIP && bt_receiver_mode) {
                        dcid = CID_BIP_LOCAL;
                        cid_bip_remote = scid;
                        bip_local_conf_done = false;
                        bip_remote_conf_done = false;
                        result = 0;
                    }

                    uint8_t rsp[8] = {
                        (uint8_t)(dcid & 0xFF), (uint8_t)(dcid >> 8),
                        (uint8_t)(scid & 0xFF), (uint8_t)(scid >> 8),
                        (uint8_t)(result & 0xFF), (uint8_t)(result >> 8),
                        0x00, 0x00
                    };
                    l2cap_send_sig(L2CAP_CONN_RSP, ident, rsp, 8);
                    if (result == 0) {
                        l2cap_send_conf_req(scid, 895);
                    }
                }
                break;
            }
            case L2CAP_CONN_RSP: {
                if (clen >= 8) {
                    uint16_t dcid   = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
                    uint16_t scid   = (uint16_t)d[2] | ((uint16_t)d[3] << 8);
                    uint16_t result = (uint16_t)d[4] | ((uint16_t)d[5] << 8);
                    if (result == 0x0000) {
                        if (scid == CID_AVDTP_SIG_LOCAL) {
                            cid_avdtp_sig_remote = dcid;
                            l2cap_send_conf_req(dcid, 895);
                        } else if (scid == CID_AVDTP_MED_LOCAL) {
                            cid_avdtp_med_remote = dcid;
                            l2cap_send_conf_req(dcid, 895);
                        } else if (scid == CID_AVCTP_LOCAL) {
                            cid_avctp_remote = dcid;
                            avctp_local_conf_done = false;
                            avctp_remote_conf_done = false;
                            l2cap_send_conf_req(dcid, 512);
                        } else if (scid == CID_BIP_LOCAL) {
                            cid_bip_remote = dcid;
                            bip_local_conf_done = false;
                            bip_remote_conf_done = false;
                            l2cap_send_conf_req(dcid, 512);
                        }
                    }
                }
                break;
            }
            case L2CAP_CONF_REQ: {
                if (clen >= 4) {
                    uint16_t dcid = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
                    uint16_t rcid = 0;
                    if (dcid == CID_SDP_LOCAL) rcid = cid_sdp_remote;
                    else if (dcid == CID_AVDTP_SIG_LOCAL) { rcid = cid_avdtp_sig_remote; avdtp_sig_remote_conf_done = true; }
                    else if (dcid == CID_AVDTP_MED_LOCAL) {
                        rcid = cid_avdtp_med_remote;
                        avdtp_med_remote_conf_done = true;
                        /* Parse remote L2CAP MTU option (Type 0x01, Length 2) */
                        uint16_t opt_off = 4;
                        while (opt_off + 2 <= clen) {
                            uint8_t otype = d[opt_off] & 0x7F;
                            uint8_t olen  = d[opt_off + 1];
                            if (opt_off + 2 + olen > clen)
                                break;
                            if (otype == 0x01 && olen == 2) {
                                uint16_t mtu = (uint16_t)d[opt_off + 2] | ((uint16_t)d[opt_off + 3] << 8);
                                if (mtu >= 48 && mtu <= 1024)
                                    remote_med_mtu = mtu;
                            }
                            opt_off += (uint16_t)(2 + olen);
                        }
                    }
                    else if (dcid == CID_AVCTP_LOCAL) {
                        rcid = cid_avctp_remote;
                        avctp_remote_conf_done = true;
                    }
                    else if (dcid == CID_BIP_LOCAL) {
                        rcid = cid_bip_remote;
                        bip_remote_conf_done = true;
                    }

                    uint8_t rsp[6] = {
                        (uint8_t)(rcid & 0xFF), (uint8_t)(rcid >> 8),
                        0x00, 0x00, /* Flags */
                        0x00, 0x00  /* Result: Success */
                    };
                    l2cap_send_sig(L2CAP_CONF_RSP, ident, rsp, 6);
                    if (dcid == CID_AVCTP_LOCAL && avctp_local_conf_done && avctp_remote_conf_done) {
                        if (bt_receiver_mode)
                            request_receiver_metadata();
                        else if (!avrcp_remote_vol_reg_sent) {
                            avrcp_register_remote_volume_notify();
                            avrcp_send_set_absolute_volume(avrcp_abs_volume);
                        }
                    }
                    check_avdtp_channels_ready();
                    receiver_bip_try_connect();
                }
                break;
            }
            case L2CAP_CONF_RSP: {
                if (clen >= 6) {
                    uint16_t scid   = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
                    uint16_t result = (uint16_t)d[4] | ((uint16_t)d[5] << 8);
                    if (result == 0x0000) {
                        if (scid == CID_AVDTP_SIG_LOCAL) avdtp_sig_local_conf_done = true;
                        else if (scid == CID_AVDTP_MED_LOCAL) avdtp_med_local_conf_done = true;
                        else if (scid == CID_AVCTP_LOCAL) {
                            avctp_local_conf_done = true;
                            if (avctp_remote_conf_done) {
                                if (bt_receiver_mode)
                                    request_receiver_metadata();
                                else if (!avrcp_remote_vol_reg_sent) {
                                    avrcp_register_remote_volume_notify();
                                    avrcp_send_set_absolute_volume(avrcp_abs_volume);
                                }
                            }
                        }
                        else if (scid == CID_BIP_LOCAL)
                            bip_local_conf_done = true;
                        check_avdtp_channels_ready();
                        receiver_bip_try_connect();
                    }
                }
                break;
            }
            case L2CAP_DISCONN_REQ: {
                if (clen >= 4) {
                    uint16_t dcid = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
                    uint16_t scid = (uint16_t)d[2] | ((uint16_t)d[3] << 8);
                    uint8_t rsp[4] = { d[0], d[1], d[2], d[3] };
                    l2cap_send_sig(L2CAP_DISCONN_RSP, ident, rsp, 4);
                    if (dcid == CID_SDP_LOCAL || scid == cid_sdp_remote) cid_sdp_remote = 0;
                    if (dcid == CID_AVDTP_MED_LOCAL || scid == cid_avdtp_med_remote) {
                        bt_log("A2DP media channel disconnected by remote; scheduling stream recovery\n");
                        cid_avdtp_med_remote = 0;
                        avdtp_reset_stream_state(false);
                    }
                    if (dcid == CID_AVDTP_SIG_LOCAL || scid == cid_avdtp_sig_remote) {
                        bt_log("A2DP signaling channel disconnected by remote; scheduling full AVDTP recovery\n");
                        avdtp_reset_stream_state(true);
                    }
                    if (dcid == CID_BIP_LOCAL || scid == cid_bip_remote) {
                        cid_bip_remote = 0;
                        bip_local_conf_done = false;
                        bip_remote_conf_done = false;
                        bip_obex_connected = false;
                        receiver_art_connect_pending = false;
                    }
                }
                break;
            }
            case L2CAP_ECHO_REQ:
                l2cap_send_sig(L2CAP_ECHO_RSP, ident, d, clen);
                break;
            case L2CAP_INFO_REQ: {
                if (clen >= 2) {
                    uint16_t info_type = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
                    if (info_type == 0x0002) { /* Extended Features Mask */
                        uint8_t rsp[8] = { 0x02, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00 };
                        l2cap_send_sig(L2CAP_INFO_RSP, ident, rsp, 8);
                    } else {
                        uint8_t rsp[4] = { d[0], d[1], 0x01, 0x00 }; /* Not supported */
                        l2cap_send_sig(L2CAP_INFO_RSP, ident, rsp, 4);
                    }
                }
                break;
            }
            default:
                break;
        }
        off += 4 + clen;
    }
}

/* ============================================================================
 * Multi-Device Auxiliary Connections & BLE GATT / HOGP Stack
 * ============================================================================ */
static struct bt_aux_conn *aux_conn_find_by_handle(uint16_t handle)
{
    for (int i = 0; i < INNI_BT_MAX_CONNECTIONS; i++) {
        if (aux_conns[i].active && aux_conns[i].handle == handle)
            return &aux_conns[i];
    }
    return NULL;
}

static struct bt_aux_conn *aux_conn_find_by_bdaddr(const uint8_t bd[6])
{
    for (int i = 0; i < INNI_BT_MAX_CONNECTIONS; i++) {
        if (aux_conns[i].active && memcmp(aux_conns[i].bdaddr, bd, 6) == 0)
            return &aux_conns[i];
    }
    return NULL;
}

static struct bt_aux_conn *aux_conn_alloc(uint16_t handle, const uint8_t bd[6],
                                          bool is_le, uint8_t addr_type, const char *name)
{
    struct bt_aux_conn *c = aux_conn_find_by_bdaddr(bd);
    if (!c) {
        for (int i = 0; i < INNI_BT_MAX_CONNECTIONS; i++) {
            if (!aux_conns[i].active) {
                c = &aux_conns[i];
                break;
            }
        }
    }
    if (!c)
        return NULL;
    memset(c, 0, sizeof(*c));
    c->active = true;
    c->handle = handle;
    memcpy(c->bdaddr, bd, 6);
    c->is_le = is_le;
    c->addr_type = addr_type;
    c->att_mtu = 23;
    if (name && name[0]) {
        strncpy(c->name, name, sizeof(c->name) - 1);
        c->name[sizeof(c->name) - 1] = '\0';
    } else {
        snprintf(c->name, sizeof(c->name), "%02X:%02X:%02X:%02X:%02X:%02X",
                 bd[5], bd[4], bd[3], bd[2], bd[1], bd[0]);
    }
    return c;
}

static void aux_dispatch_hid_consumer_report(const uint8_t *data, size_t len)
{
    if (!data || len == 0 || !bt_cbs.on_avrcp_passthrough)
        return;

    /* Standard HID Consumer Control bitmask (1-2 bytes) or 16-bit usage code */
    uint16_t bits = data[0];
    if (len >= 2)
        bits |= ((uint16_t)data[1] << 8);
    if (bits == 0)
        return;

    /* Common 16-bit HID Consumer Usage IDs (when sent as usage value) */
    if (bits == 0x00CD) { bt_cbs.on_avrcp_passthrough(0x44); return; } /* Play/Pause */
    if (bits == 0x00B5) { bt_cbs.on_avrcp_passthrough(0x4B); return; } /* Next Track */
    if (bits == 0x00B6) { bt_cbs.on_avrcp_passthrough(0x4C); return; } /* Prev Track */
    if (bits == 0x00E9) { bt_cbs.on_avrcp_passthrough(0x41); return; } /* Volume Up */
    if (bits == 0x00EA) { bt_cbs.on_avrcp_passthrough(0x42); return; } /* Volume Down */

    /* Common 1-byte bitfield HID Consumer Control remotes (e.g. AB Shutter / media buttons) */
    if (len <= 2) {
        if (bits & 0x01) bt_cbs.on_avrcp_passthrough(0x44); /* Play/Pause */
        if (bits & 0x02) bt_cbs.on_avrcp_passthrough(0x4B); /* Next */
        if (bits & 0x04) bt_cbs.on_avrcp_passthrough(0x4C); /* Prev */
        if (bits & 0x08) bt_cbs.on_avrcp_passthrough(0x41); /* Vol Up */
        if (bits & 0x10) bt_cbs.on_avrcp_passthrough(0x42); /* Vol Down */
    }
}

static void ble_att_send_next_cccd(struct bt_aux_conn *conn)
{
    if (conn->cccd_idx >= conn->cccd_count) {
        conn->gatt_state = 5; /* Ready */
        return;
    }
    uint16_t h = conn->cccd_handles[conn->cccd_idx++];
    uint8_t req[5] = {
        0x12, /* ATT Write Request */
        (uint8_t)(h & 0xFF), (uint8_t)(h >> 8),
        0x01, 0x00 /* Enable Notifications */
    };
    l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, req, sizeof(req));
}

static void ble_gatt_start_discovery(struct bt_aux_conn *conn)
{
    /* 1. ATT Exchange MTU Request (0x02), request 185 bytes */
    conn->gatt_state = 1;
    uint8_t mtu_req[3] = { 0x02, 185, 0x00 };
    l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, mtu_req, sizeof(mtu_req));
}

static void handle_ble_att_pdu(struct bt_aux_conn *conn, const uint8_t *pdu, uint16_t len)
{
    if (len < 1)
        return;
    uint8_t op = pdu[0];

    switch (op) {
        case 0x02: { /* Exchange MTU Request from remote */
            uint8_t rsp[3] = { 0x03, 185, 0x00 };
            l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, rsp, sizeof(rsp));
            break;
        }
        case 0x03: { /* Exchange MTU Response */
            if (len >= 3) {
                uint16_t rmtu = (uint16_t)pdu[1] | ((uint16_t)pdu[2] << 8);
                if (rmtu >= 23 && rmtu <= 185)
                    conn->att_mtu = rmtu;
            }
            /* Discover Primary Services (Read By Group Type Request 0x10, UUID 0x2800) */
            conn->gatt_state = 2;
            uint8_t req[7] = { 0x10, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x28 };
            l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, req, sizeof(req));
            break;
        }
        case 0x11: { /* Read By Group Type Response (Primary Services) */
            if (len >= 2 && conn->gatt_state == 2) {
                uint8_t entry_len = pdu[1];
                uint16_t last_end = 0;
                for (uint16_t off = 2; entry_len >= 6 && off + entry_len <= len; off += entry_len) {
                    uint16_t sh = (uint16_t)pdu[off] | ((uint16_t)pdu[off + 1] << 8);
                    uint16_t eh = (uint16_t)pdu[off + 2] | ((uint16_t)pdu[off + 3] << 8);
                    last_end = eh;
                    if (entry_len == 6) {
                        uint16_t uuid16 = (uint16_t)pdu[off + 4] | ((uint16_t)pdu[off + 5] << 8);
                        if (uuid16 == 0x1812) { /* HID Service (HOGP) */
                            conn->hid_start_handle = sh;
                            conn->hid_end_handle = eh;
                        }
                    }
                }
                if (conn->hid_start_handle != 0) {
                    /* Find CCCD descriptors (UUID 0x2902) inside HID service via Find Information */
                    conn->gatt_state = 3;
                    conn->cccd_count = 0;
                    conn->cccd_idx = 0;
                    uint8_t req[5] = {
                        0x04, /* Find Information Request */
                        (uint8_t)(conn->hid_start_handle & 0xFF),
                        (uint8_t)(conn->hid_start_handle >> 8),
                        (uint8_t)(conn->hid_end_handle & 0xFF),
                        (uint8_t)(conn->hid_end_handle >> 8)
                    };
                    l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, req, sizeof(req));
                } else if (last_end != 0 && last_end < 0xFFFF) {
                    uint16_t next_start = (uint16_t)(last_end + 1);
                    uint8_t req[7] = {
                        0x10,
                        (uint8_t)(next_start & 0xFF), (uint8_t)(next_start >> 8),
                        0xFF, 0xFF, 0x00, 0x28
                    };
                    l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, req, sizeof(req));
                } else {
                    conn->gatt_state = 5;
                }
            }
            break;
        }
        case 0x05: { /* Find Information Response */
            if (len >= 2 && conn->gatt_state == 3) {
                uint8_t fmt = pdu[1]; /* 1 = 16-bit UUID (4 bytes/entry), 2 = 128-bit UUID (18 bytes/entry) */
                uint8_t step = (fmt == 1) ? 4 : 18;
                uint16_t last_h = 0;
                for (uint16_t off = 2; off + step <= len; off += step) {
                    uint16_t h = (uint16_t)pdu[off] | ((uint16_t)pdu[off + 1] << 8);
                    last_h = h;
                    if (fmt == 1) {
                        uint16_t uuid16 = (uint16_t)pdu[off + 2] | ((uint16_t)pdu[off + 3] << 8);
                        if (uuid16 == 0x2902 && conn->cccd_count < 8)
                            conn->cccd_handles[conn->cccd_count++] = h;
                    }
                }
                if (last_h != 0 && last_h < conn->hid_end_handle) {
                    uint16_t next_h = (uint16_t)(last_h + 1);
                    uint8_t req[5] = {
                        0x04,
                        (uint8_t)(next_h & 0xFF), (uint8_t)(next_h >> 8),
                        (uint8_t)(conn->hid_end_handle & 0xFF),
                        (uint8_t)(conn->hid_end_handle >> 8)
                    };
                    l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, req, sizeof(req));
                } else {
                    conn->gatt_state = 4;
                    ble_att_send_next_cccd(conn);
                }
            }
            break;
        }
        case 0x13: { /* Write Response */
            if (conn->gatt_state == 4)
                ble_att_send_next_cccd(conn);
            break;
        }
        case 0x01: { /* Error Response */
            if (conn->gatt_state == 2) {
                if (conn->hid_start_handle != 0) {
                    conn->gatt_state = 3;
                    uint8_t req[5] = {
                        0x04,
                        (uint8_t)(conn->hid_start_handle & 0xFF),
                        (uint8_t)(conn->hid_start_handle >> 8),
                        (uint8_t)(conn->hid_end_handle & 0xFF),
                        (uint8_t)(conn->hid_end_handle >> 8)
                    };
                    l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, req, sizeof(req));
                } else {
                    conn->gatt_state = 5;
                }
            } else if (conn->gatt_state == 3) {
                conn->gatt_state = 4;
                ble_att_send_next_cccd(conn);
            } else if (conn->gatt_state == 4) {
                ble_att_send_next_cccd(conn);
            }
            break;
        }
        case 0x1B: /* Handle Value Notification */
        case 0x1D: { /* Handle Value Indication */
            if (len >= 3) {
                uint16_t attr_h = (uint16_t)pdu[1] | ((uint16_t)pdu[2] << 8);
                const uint8_t *val = &pdu[3];
                size_t val_len = (size_t)(len - 3);
                if (op == 0x1D) {
                    uint8_t cfm = 0x1E; /* Handle Value Confirmation */
                    l2cap_send_pdu_handle(conn->handle, CID_ATT_FIXED, true, &cfm, 1);
                }
                if (bt_ble_notify_cb)
                    bt_ble_notify_cb(conn->bdaddr, attr_h, val, val_len);
                if (conn->hid_start_handle != 0 &&
                    attr_h >= conn->hid_start_handle && attr_h <= conn->hid_end_handle) {
                    aux_dispatch_hid_consumer_report(val, val_len);
                }
            }
            break;
        }
        default:
            break;
    }
}

static void handle_aux_classic_acl(struct bt_aux_conn *conn, uint16_t cid,
                                   const uint8_t *payload, uint16_t len)
{
    if (cid == 0x0001) { /* L2CAP Signaling on aux Classic link */
        size_t off = 0;
        while (off + 4 <= len) {
            uint8_t code = payload[off];
            uint8_t ident = payload[off + 1];
            uint16_t clen = (uint16_t)payload[off + 2] | ((uint16_t)payload[off + 3] << 8);
            const uint8_t *d = &payload[off + 4];
            if (off + 4 + clen > len)
                break;
            if (code == L2CAP_CONN_REQ && clen >= 4) {
                uint16_t psm = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
                uint16_t scid = (uint16_t)d[2] | ((uint16_t)d[3] << 8);
                uint16_t dcid = 0;
                uint16_t result = 0x0002; /* PSM not supported */
                if (psm == PSM_AVCTP) {
                    dcid = CID_AVCTP_LOCAL;
                    conn->cid_avctp_remote = scid;
                    result = 0;
                } else if (psm == PSM_HID_CTRL) {
                    dcid = CID_HID_CTRL_LOCAL;
                    conn->cid_hid_ctrl_remote = scid;
                    result = 0;
                } else if (psm == PSM_HID_INTR) {
                    dcid = CID_HID_INTR_LOCAL;
                    conn->cid_hid_intr_remote = scid;
                    result = 0;
                }
                uint8_t rsp[12] = {
                    L2CAP_CONN_RSP, ident, 8, 0,
                    (uint8_t)(dcid & 0xFF), (uint8_t)(dcid >> 8),
                    (uint8_t)(scid & 0xFF), (uint8_t)(scid >> 8),
                    (uint8_t)(result & 0xFF), (uint8_t)(result >> 8),
                    0, 0
                };
                l2cap_send_pdu_handle(conn->handle, 0x0001, false, rsp, sizeof(rsp));
                if (result == 0) {
                    uint8_t conf[12] = {
                        L2CAP_CONF_REQ, l2cap_ident++, 8, 0,
                        (uint8_t)(scid & 0xFF), (uint8_t)(scid >> 8),
                        0, 0, 0x01, 0x02, 0x00, 0x02 /* MTU 512 */
                    };
                    l2cap_send_pdu_handle(conn->handle, 0x0001, false, conf, sizeof(conf));
                }
            } else if (code == L2CAP_CONF_REQ && clen >= 4) {
                uint16_t dcid = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
                uint16_t rcid = (dcid == CID_AVCTP_LOCAL) ? conn->cid_avctp_remote :
                                (dcid == CID_HID_CTRL_LOCAL) ? conn->cid_hid_ctrl_remote :
                                (dcid == CID_HID_INTR_LOCAL) ? conn->cid_hid_intr_remote : 0;
                if (rcid) {
                    uint8_t rsp[10] = {
                        L2CAP_CONF_RSP, ident, 6, 0,
                        (uint8_t)(rcid & 0xFF), (uint8_t)(rcid >> 8),
                        0, 0, 0, 0
                    };
                    l2cap_send_pdu_handle(conn->handle, 0x0001, false, rsp, sizeof(rsp));
                }
            } else if (code == L2CAP_DISCONN_REQ && clen >= 4) {
                uint8_t rsp[8] = { L2CAP_DISCONN_RSP, ident, 4, 0, d[0], d[1], d[2], d[3] };
                l2cap_send_pdu_handle(conn->handle, 0x0001, false, rsp, sizeof(rsp));
            }
            off += 4 + clen;
        }
    } else if (cid == CID_AVCTP_LOCAL && len >= 8) {
        uint8_t avctp_hdr = payload[0];
        if ((avctp_hdr & 0x02) == 0 && payload[5] == 0x7C) { /* PASS THROUGH */
            uint8_t op_id = payload[6] & 0x7F;
            bool released = (payload[6] & 0x80) != 0;
            uint8_t rsp[8];
            memcpy(rsp, payload, 8);
            rsp[0] = (uint8_t)(avctp_hdr | 0x02);
            rsp[3] = 0x09; /* ACCEPTED */
            l2cap_send_pdu_handle(conn->handle, conn->cid_avctp_remote, false, rsp, 8);
            if (!released && bt_cbs.on_avrcp_passthrough)
                bt_cbs.on_avrcp_passthrough(op_id);
        }
    } else if (cid == CID_HID_INTR_LOCAL && len >= 2) {
        /* HID Input Report: byte 0 = 0xA1 (DATA|INPUT), byte 1+ = report */
        if (payload[0] == 0xA1)
            aux_dispatch_hid_consumer_report(&payload[1], (size_t)(len - 1));
    }
}

static struct inni_bt_ble_device *ble_find_or_create_device(const uint8_t bd[6], uint8_t addr_type)
{
    for (int i = 0; i < ble_num_devices; i++) {
        if (memcmp(ble_devices[i].bdaddr, bd, 6) == 0)
            return &ble_devices[i];
    }
    if (ble_num_devices >= INNI_BT_BLE_MAX_DEVICES)
        return NULL;
    struct inni_bt_ble_device *d = &ble_devices[ble_num_devices++];
    memset(d, 0, sizeof(*d));
    memcpy(d->bdaddr, bd, 6);
    d->addr_type = addr_type;
    d->handle = 0xFFFF;
    snprintf(d->name, sizeof(d->name), "%02X:%02X:%02X:%02X:%02X:%02X",
             bd[5], bd[4], bd[3], bd[2], bd[1], bd[0]);
    return d;
}

static void parse_ble_ad_data(const uint8_t *ad, size_t len, struct inni_bt_ble_device *d)
{
    size_t pos = 0;
    while (pos < len) {
        uint8_t elen = ad[pos];
        if (elen == 0 || pos + 1 + elen > len)
            break;
        uint8_t etype = ad[pos + 1];
        if ((etype == 0x09 || etype == 0x08) && elen > 1) {
            size_t copy_len = elen - 1;
            if (copy_len >= sizeof(d->name))
                copy_len = sizeof(d->name) - 1;
            memcpy(d->name, &ad[pos + 2], copy_len);
            d->name[copy_len] = '\0';
        } else if ((etype == 0x02 || etype == 0x03) && elen >= 3) {
            for (size_t i = 2; i + 1 <= elen; i += 2) {
                uint16_t uuid16 = (uint16_t)ad[pos + i] | ((uint16_t)ad[pos + i + 1] << 8);
                if (uuid16 == 0x1812)
                    d->has_hid = true;
            }
        } else if (etype == 0x16 && elen >= 4) {
            /* BLE Battery Service Data (UUID 0x180F) */
            uint16_t uuid16 = (uint16_t)ad[pos + 2] | ((uint16_t)ad[pos + 3] << 8);
            if (uuid16 == 0x180F && ad[pos + 4] <= 100) {
                bt_battery_pct = (int)ad[pos + 4];
            }
        } else if (etype == 0xFF && elen >= 15 &&
                   ad[pos + 2] == 0x4C && ad[pos + 3] == 0x00 &&
                   ad[pos + 4] == 0x07) {
            /* Apple Continuity Proximity Pairing (AirPods L/R/Case battery) */
            uint8_t status = ad[pos + 10];
            uint8_t b1 = ad[pos + 11] & 0x0F;
            uint8_t b2 = (ad[pos + 11] >> 4) & 0x0F;
            uint8_t bc = ad[pos + 12] & 0x0F;
            bool flipped = (status & 0x20) == 0;
            int lp = (flipped ? b1 : b2) <= 10 ? (int)(flipped ? b1 : b2) * 10 : -1;
            int rp = (flipped ? b2 : b1) <= 10 ? (int)(flipped ? b2 : b1) * 10 : -1;
            int cp = (bc <= 10) ? (int)bc * 10 : -1;
            bt_airpods_left_pct = lp;
            bt_airpods_right_pct = rp;
            bt_airpods_case_pct = cp;
            if (lp >= 0 && rp >= 0)
                bt_battery_pct = (lp < rp) ? lp : rp;
            else if (lp >= 0)
                bt_battery_pct = lp;
            else if (rp >= 0)
                bt_battery_pct = rp;
        }
        pos += 1 + elen;
    }
}

static void handle_acl_packet(const uint8_t *pkt, size_t len)
{
    /* pkt[0] == 0x02, pkt[1..2] == handle|flags, pkt[3..4] == acl_len, pkt[5..6] == l2cap_len, pkt[7..8] == cid */
    if (len < 9)
        return;
    uint16_t handle    = ((uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8)) & 0x0FFF;
    uint16_t l2cap_len = (uint16_t)pkt[5] | ((uint16_t)pkt[6] << 8);
    uint16_t cid       = (uint16_t)pkt[7] | ((uint16_t)pkt[8] << 8);
    if (len < (size_t)(9 + l2cap_len))
        l2cap_len = (uint16_t)(len - 9);

    const uint8_t *payload = &pkt[9];

    /* Route auxiliary Classic/BLE connections separately from primary A2DP audio link */
    if (handle != acl_handle) {
        struct bt_aux_conn *aux = aux_conn_find_by_handle(handle);
        if (aux) {
            if (aux->is_le) {
                if (cid == CID_ATT_FIXED)
                    handle_ble_att_pdu(aux, payload, l2cap_len);
            } else {
                handle_aux_classic_acl(aux, cid, payload, l2cap_len);
            }
        }
        return;
    }
    if (cid == 0x0001) {
        handle_l2cap_sig(payload, l2cap_len);
    } else if (cid == CID_SDP_LOCAL) {
        handle_sdp_pdu(payload, l2cap_len);
    } else if (cid == CID_AVDTP_SIG_LOCAL) {
        handle_avdtp_sig_pdu(payload, l2cap_len);
    } else if (cid == CID_AVCTP_LOCAL) {
        handle_avctp_pdu(payload, l2cap_len);
    } else if (cid == CID_BIP_LOCAL && bt_receiver_mode) {
        handle_receiver_bip_pdu(payload, l2cap_len);
    } else if (cid == CID_AVDTP_MED_LOCAL && bt_receiver_mode &&
               a2dp_streaming && a2dp_sbc_ready && l2cap_len > 13) {
        const uint8_t *rtp = payload;
        uint8_t frame_count = rtp[12] & 0x3F;
        size_t offset = 13;
        for (uint8_t i = 0; i < frame_count && offset < l2cap_len; i++) {
            int16_t decoded[512];
            size_t decoded_bytes = 0;
            ssize_t consumed = sbc_decode(&a2dp_sbc, &rtp[offset],
                                          l2cap_len - offset, decoded,
                                          sizeof(decoded), &decoded_bytes);
            if (consumed <= 0 || decoded_bytes == 0)
                break;
            offset += (size_t)consumed;
            size_t samples = decoded_bytes / sizeof(int16_t);
            if (a2dp_sbc.mode == SBC_MODE_MONO) {
                for (size_t sample = samples; sample > 0; sample--) {
                    int16_t value = decoded[sample - 1];
                    decoded[(sample - 1) * 2] = value;
                    decoded[(sample - 1) * 2 + 1] = value;
                }
                samples *= 2;
            }
            inni_audio_receiver_write(decoded, samples / 2);
        }
    }
}

/* ============================================================================
 * HCI Event Handler
 * ============================================================================ */
static void step_remote_name_resolution(void)
{
    pthread_mutex_lock(&bt_mtx);
    while (resolve_idx < bt_num_devices) {
        struct inni_bt_device *d = &bt_devices[resolve_idx];
        if (!d->paired && is_placeholder_name(d->name)) {
            uint8_t cmd[10];
            memcpy(&cmd[0], d->bdaddr, 6);
            memcpy(resolving_name_bdaddr, d->bdaddr, 6);
            cmd[6] = 0x01; /* Page Scan Repetition Mode R1 */
            cmd[7] = 0x00; /* Reserved */
            cmd[8] = 0x00; /* Clock offset lo */
            cmd[9] = 0x00; /* Clock offset hi */
            pthread_mutex_unlock(&bt_mtx);
            hci_send_cmd(0x0419, cmd, 10); /* HCI_Remote_Name_Request */
            return;
        }
        resolve_idx++;
    }
    resolving_names = false;
    if (bt_state == INNI_BT_STATE_SCANNING)
        bt_state = (acl_handle != 0xFFFF) ? (a2dp_streaming ? INNI_BT_STATE_STREAMING : INNI_BT_STATE_CONNECTED) : INNI_BT_STATE_IDLE;
    pthread_mutex_unlock(&bt_mtx);
}

static void parse_eir_name(const uint8_t *eir, size_t max_len, char *out_name, size_t name_sz)
{
    size_t pos = 0;
    while (pos < max_len) {
        uint8_t elen = eir[pos];
        if (elen == 0 || pos + 1 + elen > max_len)
            break;
        uint8_t etype = eir[pos + 1];
        if ((etype == 0x09 || etype == 0x08) && elen > 1) { /* Complete or Shortened Local Name */
            size_t copy_len = elen - 1;
            if (copy_len >= name_sz)
                copy_len = name_sz - 1;
            memcpy(out_name, &eir[pos + 2], copy_len);
            out_name[copy_len] = '\0';
            return;
        }
        pos += 1 + elen;
    }
}

static void handle_hci_event(const uint8_t *pkt, size_t len)
{
    /* pkt[0] == 0x04, pkt[1] == evt_code, pkt[2] == plen, pkt[3..] == params */
    if (len < 3)
        return;
    uint8_t evt  = pkt[1];
    uint8_t plen = pkt[2];
    const uint8_t *p = &pkt[3];
    if (len < (size_t)(3 + plen))
        return;

    switch (evt)
    {
        case 0x01: /* Inquiry Complete */
            resolving_names = true;
            resolve_idx = 0;
            step_remote_name_resolution();
            break;

        case 0x02: /* Standard Inquiry Result */ {
            if (plen >= 1) {
                uint8_t num = p[0];
                pthread_mutex_lock(&bt_mtx);
                for (uint8_t i = 0; i < num && (1 + (i + 1) * 14) <= plen; i++) {
                    const uint8_t *entry = &p[1 + i * 14];
                    find_or_create_device(entry);
                }
                pthread_mutex_unlock(&bt_mtx);
            }
            break;
        }

        case 0x22: /* Inquiry Result with RSSI */ {
            if (plen >= 1) {
                uint8_t num = p[0];
                pthread_mutex_lock(&bt_mtx);
                for (uint8_t i = 0; i < num && (1 + (i + 1) * 14) <= plen; i++) {
                    const uint8_t *entry = &p[1 + i * 14];
                    struct inni_bt_device *d = find_or_create_device(entry);
                    if (d) d->rssi = (int8_t)entry[13];
                }
                pthread_mutex_unlock(&bt_mtx);
            }
            break;
        }

        case 0x2F: /* Extended Inquiry Result */ {
            if (plen >= 15) {
                pthread_mutex_lock(&bt_mtx);
                struct inni_bt_device *d = find_or_create_device(&p[1]);
                if (d) {
                    d->rssi = (int8_t)p[14];
                    if (plen > 15) {
                        parse_eir_name(&p[15], plen - 15, d->name, sizeof(d->name));
                    }
                }
                pthread_mutex_unlock(&bt_mtx);
            }
            break;
        }

        case 0x07: /* Remote Name Request Complete */ {
            if (plen >= 7) {
                uint8_t status = p[0];
                const uint8_t *bd = &p[1];
                if (status == 0x00 && plen > 7) {
                    pthread_mutex_lock(&bt_mtx);
                    struct inni_bt_device *d = find_or_create_device(bd);
                    if (d && p[7] != '\0') {
                        strncpy(d->name, (const char *)&p[7], sizeof(d->name) - 1);
                        d->name[sizeof(d->name) - 1] = '\0';
                        if (d->paired)
                            save_paired_devices();
                        if (d->connected)
                            strncpy(connected_name, d->name, sizeof(connected_name) - 1);
                    }
                    pthread_mutex_unlock(&bt_mtx);
                }
            }
            if (resolving_names) {
                resolve_idx++;
                step_remote_name_resolution();
            }
            break;
        }

        case 0x04: /* Connection Request (Incoming ACL or SCO) */ {
            if (plen >= 10) {
                uint8_t link_type = p[9];
                if (link_type == 0x00 || link_type == 0x02) {
                    /* Incoming SCO / eSCO connection request */
                    uint8_t accept[21];
                    memcpy(&accept[0], &p[0], 6);
                    accept[6] = 0x40; accept[7] = 0x1F; accept[8] = 0x00; accept[9] = 0x00;
                    accept[10] = 0x40; accept[11] = 0x1F; accept[12] = 0x00; accept[13] = 0x00;
                    accept[14] = 0xFF; accept[15] = 0xFF;
                    accept[16] = 0x60; accept[17] = 0x00;
                    accept[18] = 0x01;
                    accept[19] = 0x88; accept[20] = 0x03;
                    hci_send_cmd(0x0429, accept, 21);
                    bt_log("[bt-y1] Accepted incoming SCO connection request\n");
                } else {
                    /* Incoming ACL connection request */
                    uint8_t accept[7];
                    memcpy(&accept[0], &p[0], 6);
                    accept[6] = 0x00; /* Become Master (0x00) for clean A2DP streaming */
                    avdtp_initiator = false;
                    hci_send_cmd(0x0409, accept, 7); /* HCI_Accept_Connection_Request */
                }
            }
            break;
        }

        case 0x03: /* Connection Complete */ {
            if (plen >= 11) {
                uint8_t status = p[0];
                uint16_t handle = ((uint16_t)p[1] | ((uint16_t)p[2] << 8)) & 0x0FFF;
                const uint8_t *bd = &p[3];
                if (status == 0x00 && acl_handle != 0xFFFF) {
                    /* Primary audio link is already active: register as auxiliary multi-device connection */
                    pthread_mutex_lock(&bt_mtx);
                    struct inni_bt_device *d = find_or_create_device(bd);
                    const char *name = d ? d->name : NULL;
                    if (d) d->connected = true;
                    struct bt_aux_conn *aux = aux_conn_alloc(handle, bd, false, 0, name);
                    pthread_mutex_unlock(&bt_mtx);
                    if (aux) {
                        char msg[96];
                        snprintf(msg, sizeof(msg), "Aux ACL Connected handle=0x%04X (%s)\n", handle, aux->name);
                        bt_log(msg);
                    }
                    break;
                }
                if (status == 0x00) {
                    bool initiated = avdtp_initiator;
                    acl_connect_pending = false;
                    reset_bt_session();
                    avdtp_initiator = initiated;
                    acl_handle = handle;
                    acl_connect_ms = bt_monotonic_ms();
                    last_pcm_time_ms = acl_connect_ms;
                    bt_autoconnect_retries = 0;
                    bt_autoconnect_retry_ms = 0;
                    if (!bt_receiver_mode) {
                        /* Disable Page/Inquiry Scan while connected to headphones to stop
                         * periodic 1.28s MT6627 2.4GHz RX listen windows during playback. */
                        uint8_t scan_off = 0x00;
                        hci_send_cmd(0x0C1A, &scan_off, 1);
                    }
                    sbc_is_xq = false;
                    memcpy(active_bdaddr, bd, 6);

                    pthread_mutex_lock(&bt_mtx);
                    for (int i = 0; i < bt_num_devices; i++)
                        bt_devices[i].connected = false;
                    struct inni_bt_device *d = find_or_create_device(bd);
                    if (d) {
                        d->connected = true;
                        strncpy(connected_name, d->name, sizeof(connected_name) - 1);
                        move_paired_device_to_end(d);
                    }
                    bt_state = INNI_BT_STATE_CONNECTED;
                    pthread_mutex_unlock(&bt_mtx);

                    char msg[96];
                    snprintf(msg, sizeof(msg), "ACL Connected handle=0x%04X (%s)\n", acl_handle, connected_name);
                    bt_log(msg);

                    if (pending_override_connect) {
                        if (memcmp(active_bdaddr, pending_override_bdaddr,
                                   sizeof(active_bdaddr)) == 0) {
                            pending_override_connect = false;
                            pending_override_ms = 0;
                        } else if (bt_is_target_enabled()) {
                            memcpy(pending_switch_bdaddr, pending_override_bdaddr,
                                   sizeof(pending_switch_bdaddr));
                            pending_switch_connect = true;
                            pending_switch_ms = bt_monotonic_ms();
                            connect_retry_count = 0;
                            connect_retry_at_ms = 0;
                            bt_autoconnect_attempted = true;
                            bt_autoconnect_retries = 0;
                            bt_autoconnect_retry_ms = 0;
                            pending_override_connect = false;
                            pending_override_ms = 0;
                            uint8_t disc[3] = {
                                (uint8_t)(acl_handle & 0xFF),
                                (uint8_t)(acl_handle >> 8),
                                0x13
                            };
                            hci_send_cmd(0x0406, disc, sizeof(disc));
                            bt_state = INNI_BT_STATE_CONNECTING;
                            bt_log("Connected to previous device; switching to selected Bluetooth device\n");
                            break;
                        }
                    }

                    /* Request Remote Name if unknown */
                    if (is_placeholder_name(connected_name)) {
                        uint8_t rnr[10] = { bd[0], bd[1], bd[2], bd[3], bd[4], bd[5], 0x01, 0x00, 0x00, 0x00 };
                        hci_send_cmd(0x0419, rnr, 10);
                    }

                    /* Set 20s Link Supervision Timeout (0x7D00 slots) for stable AirPods/A2DP links */
                    uint8_t lst[4] = {
                        (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8),
                        0x00, 0x7D
                    };
                    hci_send_cmd(0x0C37, lst, 4); /* HCI_Write_Link_Supervision_Timeout */

                    /* If we initiated the connection, request authentication -> encryption -> L2CAP AVDTP */
                    if (avdtp_initiator || bt_receiver_mode) {
                        uint8_t auth[2] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8) };
                        acl_auth_pending = true;
                        acl_enc_pending = false;
                        acl_encrypted = false;
                        acl_auth_retries = 0;
                        hci_send_cmd(0x0411, auth, 2); /* HCI_Authentication_Requested */
                    }
                } else {
                    char msg[96];
                    snprintf(msg, sizeof(msg), "ACL Connection failed status=0x%02X\n", status);
                    bt_log(msg);
                    /* Never clobber an already-active ACL link (e.g. status 0x0B Already Exists
                     * when an incoming connection raced with our outgoing Create_Connection). */
                    if (acl_handle == 0xFFFF) {
                        acl_connect_pending = false;
                        if (pending_override_connect && bt_is_target_enabled()) {
                            pending_override_connect = false;
                            pending_override_ms = 0;
                            connect_retry_count = 0;
                            connect_retry_at_ms = 0;
                            bt_autoconnect_attempted = true;
                            bt_autoconnect_retries = 0;
                            bt_autoconnect_retry_ms = 0;
                            memcpy(req_connect_bdaddr, pending_override_bdaddr,
                                   sizeof(req_connect_bdaddr));
                            req_connect_explicit = true;
                            req_connect = true;
                            bt_state = INNI_BT_STATE_CONNECTING;
                            bt_log("Starting connection to selected Bluetooth device\n");
                        } else if (avdtp_initiator && connect_retry_count < 2 &&
                            (status == 0x04 || status == 0x08 || status == 0x0C || status == 0x10)) {
                            connect_retry_count++;
                            memcpy(connect_retry_bdaddr, bd, 6);
                            connect_retry_at_ms = bt_monotonic_ms() + 350;
                            bt_state = INNI_BT_STATE_CONNECTING;
                            bt_log("Transient connect failure; scheduling automatic retry...\n");
                        } else {
                            connect_retry_count = 0;
                            connect_retry_at_ms = 0;
                            bt_state = INNI_BT_STATE_IDLE;
                            if (bt_autoconnect_attempted && bt_autoconnect_retries < 2 &&
                                (status == 0x04 || status == 0x08)) {
                                bt_autoconnect_retries++;
                                bt_autoconnect_retry_ms = bt_monotonic_ms() + 2500;
                            }
                        }
                    }
                }
            }
            break;
        }

        case 0x3E: /* HCI LE Meta Event */ {
            if (plen < 1)
                break;
            uint8_t subevt = p[0];
            if (subevt == 0x01 && plen >= 19) { /* LE Connection Complete */
                uint8_t status = p[1];
                uint16_t handle = ((uint16_t)p[2] | ((uint16_t)p[3] << 8)) & 0x0FFF;
                uint8_t addr_type = p[5];
                const uint8_t *bd = &p[6];
                ble_connecting = false;
                if (status == 0x00) {
                    pthread_mutex_lock(&bt_mtx);
                    struct inni_bt_ble_device *d = ble_find_or_create_device(bd, addr_type);
                    const char *name = d ? d->name : NULL;
                    if (d) {
                        d->connected = true;
                        d->handle = handle;
                    }
                    struct bt_aux_conn *aux = aux_conn_alloc(handle, bd, true, addr_type, name);
                    pthread_mutex_unlock(&bt_mtx);
                    if (aux) {
                        char msg[96];
                        snprintf(msg, sizeof(msg), "[bt-y1] BLE Connected handle=0x%04X (%s)\n", handle, aux->name);
                        bt_log(msg);
                        ble_gatt_start_discovery(aux);
                    }
                } else {
                    char msg[64];
                    snprintf(msg, sizeof(msg), "[bt-y1] BLE Connection failed status=0x%02X\n", status);
                    bt_log(msg);
                }
            } else if (subevt == 0x02 && plen >= 2) { /* LE Advertising Report */
                uint8_t num_reports = p[1];
                size_t off = 2;
                pthread_mutex_lock(&bt_mtx);
                for (uint8_t i = 0; i < num_reports && off + 10 <= plen; i++) {
                    uint8_t addr_type = p[off + 1];
                    const uint8_t *bd = &p[off + 2];
                    uint8_t data_len = p[off + 8];
                    if (off + 9 + data_len + 1 > plen)
                        break;
                    int8_t rssi = (int8_t)p[off + 9 + data_len];
                    struct inni_bt_ble_device *d = ble_find_or_create_device(bd, addr_type);
                    if (d) {
                        d->rssi = rssi;
                        if (data_len > 0)
                            parse_ble_ad_data(&p[off + 9], data_len, d);
                    }
                    off += 10 + data_len;
                }
                pthread_mutex_unlock(&bt_mtx);
            }
            break;
        }

        case 0x2C: /* Synchronous Connection Complete */ {
            if (plen >= 17) {
                uint8_t status = p[0];
                if (status == 0x00) {
                    sco_handle = ((uint16_t)p[1] | ((uint16_t)p[2] << 8)) & 0x0FFF;
                    bt_log("[bt-y1] Synchronous Voice Connection (SCO/eSCO) active\n");
                } else {
                    char msg[64];
                    snprintf(msg, sizeof(msg), "[bt-y1] SCO connection failed status=0x%02X\n", status);
                    bt_log(msg);
                    sco_handle = 0xFFFF;
                }
            }
            break;
        }

        case 0x05: /* Disconnection Complete */ {
            if (plen >= 4) {
                uint16_t disc_h = ((uint16_t)p[1] | ((uint16_t)p[2] << 8)) & 0x0FFF;
                if (disc_h == sco_handle && sco_handle != 0xFFFF) {
                    sco_handle = 0xFFFF;
                    bt_log("[bt-y1] SCO Voice link disconnected\n");
                    break;
                }
                pthread_mutex_lock(&bt_mtx);
                struct bt_aux_conn *aux = aux_conn_find_by_handle(disc_h);
                if (aux) {
                    uint8_t aux_bd[6];
                    bool was_le = aux->is_le;
                    memcpy(aux_bd, aux->bdaddr, 6);
                    aux->active = false;
                    if (was_le) {
                        for (int i = 0; i < ble_num_devices; i++) {
                            if (memcmp(ble_devices[i].bdaddr, aux_bd, 6) == 0) {
                                ble_devices[i].connected = false;
                                ble_devices[i].handle = 0xFFFF;
                            }
                        }
                    } else {
                        for (int i = 0; i < bt_num_devices; i++) {
                            if (memcmp(bt_devices[i].bdaddr, aux_bd, 6) == 0)
                                bt_devices[i].connected = false;
                        }
                    }
                    pthread_mutex_unlock(&bt_mtx);
                    bt_log(was_le ? "[bt-y1] BLE device disconnected\n" : "[bt-y1] Aux Classic device disconnected\n");
                    break;
                }
                pthread_mutex_unlock(&bt_mtx);
            }
            reset_bt_session();
            sbc_is_xq = false;
            {
                /* Re-enable Page Scan (or Inquiry+Page in receiver mode) when disconnected */
                uint8_t scan_en = bt_receiver_mode ? 0x03 : 0x02;
                hci_send_cmd(0x0C1A, &scan_en, 1);
            }
            pthread_mutex_lock(&bt_mtx);
            for (int i = 0; i < bt_num_devices; i++)
                bt_devices[i].connected = false;
            if (bt_is_target_enabled())
                bt_state = INNI_BT_STATE_IDLE;
            pthread_mutex_unlock(&bt_mtx);
            bt_log("ACL Disconnected\n");
            if (bt_receiver_mode)
                inni_audio_receiver_set_active(false, a2dp_sample_rate());
            else
                inni_bt_audio_disconnect_hook();
            if (pending_switch_connect && bt_is_target_enabled()) {
                memcpy(req_connect_bdaddr, pending_switch_bdaddr,
                       sizeof(req_connect_bdaddr));
                pending_switch_connect = false;
                req_connect = true;
                bt_log("Starting connection to selected Bluetooth device\n");
            }
            break;
        }

        case 0x06: /* Authentication Complete */ {
            if (plen >= 3) {
                uint8_t status = p[0];
                acl_auth_pending = false;
                if (status == 0x00 && acl_handle != 0xFFFF) {
                    /* Enable link encryption first; open L2CAP AVDTP/AVCTP once
                     * HCI_Encryption_Change (0x08) confirms encryption is active. */
                    uint8_t enc[3] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8), 0x01 };
                    acl_enc_pending = true;
                    hci_send_cmd(0x0413, enc, 3); /* HCI_Set_Connection_Encryption */
                } else if ((status == 0x05 || status == 0x06) &&
                           acl_handle != 0xFFFF && acl_auth_retries == 0) {
                    /* Stale/missing link key on remote device: drop cached key and
                     * re-authenticate immediately so fresh SSP pairing runs on this link. */
                    acl_auth_retries = 1;
                    pthread_mutex_lock(&bt_mtx);
                    struct inni_bt_device *d = find_or_create_device(active_bdaddr);
                    if (d && d->paired) {
                        d->paired = false;
                        memset(d->link_key, 0, sizeof(d->link_key));
                        save_paired_devices();
                    }
                    pthread_mutex_unlock(&bt_mtx);
                    uint8_t auth[2] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8) };
                    acl_auth_pending = true;
                    bt_log("Auth failed (stale/missing key); retrying fresh pairing...\n");
                    hci_send_cmd(0x0411, auth, 2); /* HCI_Authentication_Requested */
                } else if (avdtp_initiator && acl_handle != 0xFFFF &&
                           cid_avdtp_sig_remote == 0 && !avdtp_sig_conn_requested) {
                    /* Even if headset didn't require auth, proceed to L2CAP AVDTP */
                    avdtp_sig_conn_requested = true;
                    l2cap_send_conn_req(PSM_AVDTP, CID_AVDTP_SIG_LOCAL);
                }
            }
            break;
        }

        case 0x08: /* Encryption Change */ {
            if (plen >= 4) {
                uint8_t status = p[0];
                uint16_t h = ((uint16_t)p[1] | ((uint16_t)p[2] << 8)) & 0x0FFF;
                uint8_t enc_en = p[3];
                if (h == acl_handle && acl_handle != 0xFFFF) {
                    acl_enc_pending = false;
                    acl_encrypted = (status == 0x00 && enc_en != 0x00);
                    if (bt_receiver_mode && cid_avctp_remote == 0) {
                        l2cap_send_conn_req(PSM_AVCTP, CID_AVCTP_LOCAL);
                    } else if (avdtp_initiator && cid_avdtp_sig_remote == 0 && !avdtp_sig_conn_requested) {
                        avdtp_sig_conn_requested = true;
                        l2cap_send_conn_req(PSM_AVDTP, CID_AVDTP_SIG_LOCAL);
                    }
                }
            }
            break;
        }

        case 0x0F: /* Command Status */ {
            if (plen >= 4) {
                uint8_t status = p[0];
                uint16_t opcode = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
                if (opcode == 0x0405 && status != 0x00 && acl_handle == 0xFFFF) {
                    /* HCI_Create_Connection rejected immediately (e.g. 0x0C Command Disallowed) */
                    char msg[96];
                    snprintf(msg, sizeof(msg), "HCI_Create_Connection cmd status=0x%02X\n", status);
                    bt_log(msg);
                    acl_connect_pending = false;
                    if (avdtp_initiator && connect_retry_count < 2) {
                        connect_retry_count++;
                        memcpy(connect_retry_bdaddr, acl_connect_bdaddr, 6);
                        connect_retry_at_ms = bt_monotonic_ms() + 450;
                        bt_state = INNI_BT_STATE_CONNECTING;
                    } else {
                        bt_state = INNI_BT_STATE_IDLE;
                    }
                } else if (opcode == 0x0411 && status != 0x00) {
                    acl_auth_pending = false;
                } else if (opcode == 0x0413 && status != 0x00) {
                    acl_enc_pending = false;
                    if (avdtp_initiator && acl_handle != 0xFFFF &&
                        cid_avdtp_sig_remote == 0 && !avdtp_sig_conn_requested) {
                        avdtp_sig_conn_requested = true;
                        l2cap_send_conn_req(PSM_AVDTP, CID_AVDTP_SIG_LOCAL);
                    }
                }
            }
            break;
        }

        case 0x14: /* Mode Change (Sniff / Active) */ {
            if (plen >= 6) {
                uint8_t mode = p[3]; /* 0x00 = Active, 0x02 = Sniff */
                if (in_sniff_mode && mode == 0x00 && !a2dp_streaming)
                    sniff_exit_count++;
                in_sniff_mode = (mode == 0x02);
            }
            break;
        }

        case 0x16: /* PIN Code Request (Legacy BT 2.0 devices) */ {
            if (plen >= 6) {
                const uint8_t *bd = &p[0];
                pthread_mutex_lock(&bt_mtx);
                struct inni_bt_device *d = find_or_create_device(bd);
                const char *pin = (d && d->pin[0]) ? d->pin : "0000";
                uint8_t pin_len = (uint8_t)strlen(pin);
                if (pin_len > 16) pin_len = 16;
                uint8_t reply[23];
                memset(reply, 0, sizeof(reply));
                memcpy(&reply[0], bd, 6);
                reply[6] = pin_len;
                memcpy(&reply[7], pin, pin_len);
                pthread_mutex_unlock(&bt_mtx);
                hci_send_cmd(0x040D, reply, 23); /* HCI_PIN_Code_Request_Reply */
            }
            break;
        }

        case 0x17: /* Link Key Request */ {
            if (plen >= 6) {
                const uint8_t *bd = &p[0];
                pthread_mutex_lock(&bt_mtx);
                struct inni_bt_device *d = find_or_create_device(bd);
                if (d && d->paired) {
                    uint8_t reply[22];
                    memcpy(&reply[0], bd, 6);
                    memcpy(&reply[6], d->link_key, 16);
                    pthread_mutex_unlock(&bt_mtx);
                    hci_send_cmd(0x040B, reply, 22); /* HCI_Link_Key_Request_Reply */
                } else {
                    pthread_mutex_unlock(&bt_mtx);
                    hci_send_cmd(0x040C, bd, 6); /* HCI_Link_Key_Request_Negative_Reply */
                }
            }
            break;
        }

        case 0x18: /* Link Key Notification (New pairing completed!) */ {
            if (plen >= 23) {
                const uint8_t *bd = &p[0];
                pthread_mutex_lock(&bt_mtx);
                struct inni_bt_device *d = find_or_create_device(bd);
                if (d) {
                    memcpy(d->link_key, &p[6], 16);
                    d->key_type = p[22];
                    d->paired = true;
                    save_paired_devices();
                }
                pthread_mutex_unlock(&bt_mtx);
                bt_log("Saved new Link Key to bt_paired.dat\n");
            }
            break;
        }

        case 0x31: /* IO Capability Request (Secure Simple Pairing) */ {
            if (plen >= 6) {
                uint8_t reply[9];
                memcpy(&reply[0], &p[0], 6);
                reply[6] = 0x03; /* IO_Capability: NoInputNoOutput ("Just Works") */
                reply[7] = 0x00; /* OOB_Data_Present: No */
                reply[8] = 0x04; /* Authentication_Requirements: General Bonding, No MITM */
                hci_send_cmd(0x042B, reply, 9); /* HCI_IO_Capability_Request_Reply */
            }
            break;
        }

        case 0x33: /* User Confirmation Request (SSP Just Works) */ {
            if (plen >= 6) {
                hci_send_cmd(0x042C, &p[0], 6); /* HCI_User_Confirmation_Request_Reply */
            }
            break;
        }

        case 0x13: /* Number Of Completed Packets */ {
            if (plen >= 1) {
                uint8_t n_handles = p[0];
                for (uint8_t i = 0; i < n_handles && (1 + i * 4 + 3) < plen; i++) {
                    uint16_t h = ((uint16_t)p[1 + i * 4] | ((uint16_t)p[2 + i * 4] << 8)) & 0x0FFF;
                    uint16_t comp = (uint16_t)p[3 + i * 4] | ((uint16_t)p[4 + i * 4] << 8);
                    if (h == acl_handle) {
                        acl_inflight -= (int)comp;
                        if (acl_inflight < 0)
                            acl_inflight = 0;
                    }
                }
            }
            break;
        }

        default:
            break;
    }
}

/* ============================================================================
 * MT6572 Bluetooth Radio Initialization Sequence
 * Reverse-engineered from libbluetooth_mtk.so (bt_init_script_6572)
 * ============================================================================ */
static int wait_cmd_complete(uint16_t expected_opcode, int timeout_ms)
{
    uint8_t buf[256];
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        struct pollfd pfd = { .fd = stpbt_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 50);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            ssize_t r = read(stpbt_fd, buf, sizeof(buf));
            if (r >= 6 && buf[0] == HCI_PKT_EVT && buf[1] == 0x0E) {
                uint16_t op = (uint16_t)buf[4] | ((uint16_t)buf[5] << 8);
                if (op == expected_opcode)
                    return 0;
            }
        }
        elapsed += 50;
    }
    return -1;
}

static int run_cmd_sync(uint16_t opcode, const void *param, uint8_t plen)
{
    if (hci_send_cmd(opcode, param, plen) < 0)
        return -1;
    return wait_cmd_complete(opcode, 1500);
}

#define WMT_IOCTL_SET_PATCH_NAME  0x4004a004
#define WMT_IOCTL_SET_STP_MODE    0x4004a005
#define WMT_IOCTL_PORT_NAME       0x4004a00d
#define WMT_IOCTL_SET_PATCH_NUM   0x4004a00e
#define WMT_IOCTL_SET_PATCH_INFO  0x4004a00f
#define WMT_IOCTL_GET_CHIP_INFO   0x8004a004
#define WMT_IOCTL_QUERY_CHIP_ID   0x8004a00c

struct wmt_patch_info {
    int download_seq;
    char addresse[4];
    char patch_name[256];
};

static bool wmt_daemon_started = false;

static int load_bt_kernel_module(const char *path, const char *params)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= 0) {
        close(fd);
        return -1;
    }
    void *image = malloc(st.st_size);
    if (!image) {
        close(fd);
        return -1;
    }
    ssize_t rb = read(fd, image, st.st_size);
    close(fd);
    if (rb != st.st_size) {
        free(image);
        return -1;
    }
    long ret = syscall(__NR_init_module, image, (unsigned long)st.st_size, params ? params : "");
    free(image);
    return (ret == 0 || errno == EEXIST) ? 0 : -1;
}

static void *wmt_patch_daemon_thread(void *arg)
{
    int wmt_fd = (int)(intptr_t)arg;

    ioctl(wmt_fd, WMT_IOCTL_SET_PATCH_NAME, "/etc/firmware");
    ioctl(wmt_fd, WMT_IOCTL_SET_STP_MODE, (3 & 0x0F) | 0x20); /* Mode 3: BTIF */
    ioctl(wmt_fd, WMT_IOCTL_PORT_NAME, 0);

    struct pollfd pfd;
    pfd.fd = wmt_fd;
    pfd.events = POLLIN;

    while (1) {
        int pr = poll(&pfd, 1, -1);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            char cmd[256] = {0};
            ssize_t rb = read(wmt_fd, cmd, 255);
            if (rb > 0 && strncmp(cmd, "srh_patch", 9) == 0) {
                (void)ioctl(wmt_fd, WMT_IOCTL_QUERY_CHIP_ID, 0);
                (void)ioctl(wmt_fd, WMT_IOCTL_GET_CHIP_INFO, 2);

                const char *patch_path = "/etc/firmware/mt6572_82_patch_e1_0_hdr.bin";
                int pfd_bin = open(patch_path, O_RDONLY | O_CLOEXEC);
                if (pfd_bin >= 0) {
                    unsigned char hdr[28] = {0};
                    if (read(pfd_bin, hdr, sizeof(hdr)) == sizeof(hdr)) {
                        int patch_num = (hdr[24] >> 4) & 0x0F;
                        int dl_seq    = hdr[24] & 0x0F;
                        if (patch_num <= 0) patch_num = 1;
                        if (dl_seq <= 0) dl_seq = 1;

                        ioctl(wmt_fd, WMT_IOCTL_SET_PATCH_NUM, patch_num);

                        struct wmt_patch_info pinfo;
                        memset(&pinfo, 0, sizeof(pinfo));
                        pinfo.download_seq = dl_seq;
                        pinfo.addresse[0] = 0;
                        pinfo.addresse[1] = (char)hdr[25];
                        pinfo.addresse[2] = (char)hdr[26];
                        pinfo.addresse[3] = (char)hdr[27];
                        strncpy(pinfo.patch_name, patch_path, sizeof(pinfo.patch_name) - 1);

                        ioctl(wmt_fd, WMT_IOCTL_SET_PATCH_INFO, &pinfo);
                    }
                    close(pfd_bin);
                }
                (void)!write(wmt_fd, "ok", 2);
            }
        }
    }
    return NULL;
}

static void ensure_mt6572_wmt_ready(void)
{
    if (wmt_daemon_started)
        return;

    mkdir("/system", 0755);
    mkdir("/system/etc", 0755);
    unlink("/system/etc/firmware");
    (void)!symlink("/etc/firmware", "/system/etc/firmware");
    mkdir("/data", 0777);

    mknod("/dev/stpwmt", S_IFCHR | 0666, makedev(190, 0));
    mknod("/dev/stpbt",  S_IFCHR | 0666, makedev(192, 0));

    if (load_bt_kernel_module("/lib/modules/mtk_stp_wmt.ko", "") == 0 ||
        load_bt_kernel_module("/mnt/sdcard/.system/bt/mtk_stp_wmt.ko", "") == 0 ||
        load_bt_kernel_module("/mnt/sdcard/.rockbox/bt/mtk_stp_wmt.ko", "") == 0) {
        bt_log("Loaded MT6572 WMT combo driver (mtk_stp_wmt.ko).\n");
    }

    if (load_bt_kernel_module("/lib/modules/mtk_stp_bt.ko", "") == 0 ||
        load_bt_kernel_module("/mnt/sdcard/.system/bt/mtk_stp_bt.ko", "") == 0 ||
        load_bt_kernel_module("/mnt/sdcard/.rockbox/bt/mtk_stp_bt.ko", "") == 0) {
        bt_log("Loaded MT6572 STP Bluetooth driver (mtk_stp_bt.ko).\n");
    }

    int wmt_fd = -1;
    for (int retry = 0; retry < 20; retry++) {
        wmt_fd = open("/dev/stpwmt", O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (wmt_fd >= 0) break;
        usleep(100000);
    }

    if (wmt_fd >= 0) {
        pthread_t tid;
        if (pthread_create(&tid, NULL, wmt_patch_daemon_thread, (void *)(intptr_t)wmt_fd) == 0) {
            pthread_detach(tid);
            wmt_daemon_started = true;
            usleep(50000); /* Allow WMT ioctl setup to complete before opening /dev/stpbt */
        } else {
            close(wmt_fd);
        }
    }
}

void inni_bt_ensure_wmt_ready(void)
{
    ensure_mt6572_wmt_ready();
    mkdir("/etc", 0755);
    mkdir("/etc/firmware", 0755);
    unlink("/etc/firmware/mt6627");
    (void)!symlink("/.system/bt/mt6627", "/etc/firmware/mt6627");
    unlink("/etc/fmr");
    (void)!symlink("/.system/bt/fmr", "/etc/fmr");
    unlink("/system/etc/fmr");
    (void)!symlink("/.system/bt/fmr", "/system/etc/fmr");
    mknod("/dev/fm", S_IFCHR | 0666, makedev(193, 0));
    if (load_bt_kernel_module("/.system/bt/mtk_fm_drv.ko", "") == 0 ||
        load_bt_kernel_module("/mnt/sdcard/.system/bt/mtk_fm_drv.ko", "") == 0) {
        bt_log("Loaded MT6572 FM driver (mtk_fm_drv.ko).\n");
    }
}

static void bt_write_owner_file(void)
{
    char comm[64] = "app";
    FILE *cf = fopen("/proc/self/comm", "r");
    if (cf) {
        if (fgets(comm, sizeof(comm), cf)) {
            char *nl = strchr(comm, '\n');
            if (nl) *nl = '\0';
        }
        fclose(cf);
    }
    FILE *f = fopen("/tmp/inni_bt_owner", "w");
    if (f) {
        fprintf(f, "%d\n%s\n", (int)getpid(), comm);
        fclose(f);
    }
}

static void bt_clear_owner_file(void)
{
    FILE *f = fopen("/tmp/inni_bt_owner", "r");
    if (!f)
        return;
    int pid = 0;
    if (fscanf(f, "%d", &pid) == 1 && pid == (int)getpid()) {
        fclose(f);
        unlink("/tmp/inni_bt_owner");
        return;
    }
    fclose(f);
}

static int inni_bt_open_hci_user(int hci_idx)
{
    char hci_sys[64];
    snprintf(hci_sys, sizeof(hci_sys), "/sys/class/bluetooth/hci%d", hci_idx);
    if (access(hci_sys, F_OK) != 0) {
        /* Activate deferred MT6572/MT6627 CONSYS driver after SD firmware mount */
        const char *act_path = "/sys/devices/platform/soc/18070000.consys/activate";
        if (access(act_path, W_OK) == 0) {
            inni_sysfs_write(act_path, "1\n");
            for (int w = 0; w < 30 && access(hci_sys, F_OK) != 0; w++)
                usleep(100000);
        }
    }

    /* Unblock Linux rfkill bluetooth switch if present */
    bt_rfkill_set_soft(false);

    int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (fd < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "ERROR: socket(AF_BLUETOOTH) failed: %s (errno=%d)\n", strerror(errno), errno);
        bt_log(msg);
        return -1;
    }

    /* HCI_CHANNEL_USER requires the adapter to be DOWN before binding.
     * Right after CONSYS activation, hci0 may briefly be in HCI_INIT/HCI_UP;
     * retry HCIDEVDOWN + bind() cleanly until the kernel releases it. */
    struct inni_sockaddr_hci addr;
    memset(&addr, 0, sizeof(addr));
    addr.hci_family  = AF_BLUETOOTH;
    addr.hci_dev     = (unsigned short)hci_idx;
    addr.hci_channel = HCI_CHANNEL_USER;

    int last_err = 0;
    for (int attempt = 0; attempt < 25; attempt++) {
        (void)ioctl(fd, HCIDEVDOWN, hci_idx);
        usleep(100000);
        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        last_err = errno;
        if (last_err != EBUSY && last_err != EAGAIN &&
            last_err != ENODEV && last_err != ETIMEDOUT &&
            last_err != EHOSTDOWN)
            break;
        usleep(150000);
    }

    {
        char msg[128];
        snprintf(msg, sizeof(msg), "ERROR: bind(HCI_CHANNEL_USER hci%d) failed: %s (errno=%d)\n",
                 hci_idx, strerror(last_err), last_err);
        bt_log(msg);
    }
    close(fd);
    return -1;
}

static bool mt6572_bt_hw_open_and_init(void)
{
    reset_bt_session();
    bool using_hci_user = false;
    int hci_idx = inni_backend_get()->bt_hci_index;
    if (hci_idx >= 0) {
        bt_log("Opening Linux HCI_CHANNEL_USER socket (hci0)...\n");
        pthread_mutex_lock(&stpbt_io_mtx);
        stpbt_fd = inni_bt_open_hci_user(hci_idx);
        if (stpbt_fd >= 0) {
            int flags = fcntl(stpbt_fd, F_GETFL, 0);
            fcntl(stpbt_fd, F_SETFL, flags | O_NONBLOCK);
            pthread_mutex_unlock(&stpbt_io_mtx);
            bt_write_owner_file();
            using_hci_user = true;
        } else {
            pthread_mutex_unlock(&stpbt_io_mtx);
            if (inni_kernel_is_nugget() || access("/dev/stpbt", F_OK) != 0) {
                bt_log("ERROR: Linux hci0 unavailable on Nugget 6.18\n");
                return false;
            }
        }
    }

    if (!using_hci_user) {
        ensure_mt6572_wmt_ready();

        bt_log("Opening /dev/stpbt (triggers MT6572 CONNSYS WMT power-on)...\n");
        pthread_mutex_lock(&stpbt_io_mtx);
        stpbt_fd = open("/dev/stpbt", O_RDWR | O_NOCTTY);
        if (stpbt_fd < 0) {
            pthread_mutex_unlock(&stpbt_io_mtx);
            char msg[128];
            snprintf(msg, sizeof(msg), "ERROR: open(/dev/stpbt) failed: %s (errno=%d)\n", strerror(errno), errno);
            bt_log(msg);
            return false;
        }

        int flags = fcntl(stpbt_fd, F_GETFL, 0);
        fcntl(stpbt_fd, F_SETFL, flags | O_NONBLOCK);
        pthread_mutex_unlock(&stpbt_io_mtx);
        bt_write_owner_file();
    }

    /* 1. MT6572/MT6627 Vendor GORM Init Script.
     * MUST run on both legacy /dev/stpbt AND Linux 6.18 HCI_CHANNEL_USER:
     * Linux HCI_CHANNEL_USER bypasses hdev->setup(), and every HCIDEVDOWN
     * powers off the BT function and loses volatile RF/TX-power registers
     * (leaving TX power at uncalibrated minimum -> instant hand-cover cutout). */
    {
        static const uint8_t bdaddr_y1[6]   = { 0x59, 0x31, 0x72, 0x65, 0x46, 0x00 }; /* 00:46:65:72:31:59 */
        static const uint8_t radio_6572[6]  = { 0x07, 0x80, 0x00, 0x06, 0x05, 0x07 };
        static const uint8_t txpwr_6572[3]  = { 0xFF, 0xFF, 0xFF };
        static const uint8_t sleep_6572[7]  = { 0x03, 0x40, 0x1F, 0x40, 0x1F, 0x00, 0x04 };

        run_cmd_sync(0xFC1A, bdaddr_y1,  6); /* GORMcmd_HCC_Set_Local_BD_Addr */
        run_cmd_sync(0xFC79, radio_6572, 6); /* GORMcmd_HCC_Set_Radio (+7 dBm TX power) */
        run_cmd_sync(0xFC93, txpwr_6572, 3); /* GORMcmd_HCC_Set_TX_Power_Offset */
        run_cmd_sync(0xFC7A, sleep_6572, 7); /* GORMcmd_HCC_Set_Sleep_Timeout */
    }
    if (run_cmd_sync(0x0C03, NULL, 0) < 0) { /* HCI_Reset */
        bt_log("Warning: HCI_Reset timed out\n");
    }

    /* 2. Standard Bluetooth 2.1 + EDR Host Controller Setup */
    uint8_t ssp_enable = 0x01;
    run_cmd_sync(0x0C56, &ssp_enable, 1); /* HCI_Write_Simple_Pairing_Mode = Enabled */

    static const uint8_t evt_mask[8] = { 0xFF, 0xFF, 0xFB, 0xFF, 0x07, 0xF8, 0xBF, 0x3D };
    run_cmd_sync(0x0C01, evt_mask, 8);    /* HCI_Set_Event_Mask */

    /* Enable Bluetooth 4.0 Low Energy (BLE) Host Support & LE Event Mask */
    static const uint8_t le_host_sup[2] = { 0x01, 0x00 };
    run_cmd_sync(0x0C6D, le_host_sup, 2); /* HCI_Write_LE_Host_Support */
    static const uint8_t le_evt_mask[8] = { 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    run_cmd_sync(0x2001, le_evt_mask, 8); /* HCI_LE_Set_Event_Mask */

    if (hci_send_cmd(0x1005, NULL, 0) == 0) { /* HCI_Read_Buffer_Size */
        uint8_t bbuf[64];
        int el = 0;
        while (el < 500) {
            struct pollfd pfd = { .fd = stpbt_fd, .events = POLLIN };
            if (poll(&pfd, 1, 50) > 0 && (pfd.revents & POLLIN)) {
                ssize_t r = read(stpbt_fd, bbuf, sizeof(bbuf));
                if (r >= 13 && bbuf[0] == HCI_PKT_EVT && bbuf[1] == 0x0E &&
                    ((uint16_t)bbuf[4] | ((uint16_t)bbuf[5] << 8)) == 0x1005 && bbuf[6] == 0x00) {
                    int mtu = (int)((uint16_t)bbuf[7] | ((uint16_t)bbuf[8] << 8));
                    int pkts = (int)((uint16_t)bbuf[10] | ((uint16_t)bbuf[11] << 8));
                    if (mtu >= 64 && mtu <= 1021)
                        acl_mtu = mtu;
                    if (pkts >= 2 && pkts <= 32)
                        acl_max_pkts = pkts;
                    break;
                }
            }
            el += 50;
        }
    }

    uint8_t local_name[248];
    memset(local_name, 0, sizeof(local_name));
    strcpy((char *)local_name, "Innioasis Y1");
    run_cmd_sync(0x0C13, local_name, 248); /* HCI_Write_Local_Name */

    static const uint8_t cod[3] = { 0x1C, 0x04, 0x2C }; /* Portable Audio / Rendering / Capturing */
    run_cmd_sync(0x0C24, cod, 3);          /* HCI_Write_Class_Of_Device */

    uint8_t inq_mode = 0x02;               /* Extended Inquiry Result format */
    run_cmd_sync(0x0C45, &inq_mode, 1);    /* HCI_Write_Inquiry_Mode */

    uint8_t page_to[2] = { 0x00, 0x40 };   /* 0x4000 slots (~10.24s) */
    run_cmd_sync(0x0C18, page_to, 2);      /* HCI_Write_Page_Timeout */

    uint8_t link_pol[2] = { 0x0F, 0x00 };  /* Enable Role Switch, Hold, Sniff, Park */
    run_cmd_sync(0x080F, link_pol, 2);     /* HCI_Write_Default_Link_Policy_Settings */

    /* Only enable Inquiry + Page scan in Receiver mode; otherwise Page Scan only (0x02) to save idle power */
    uint8_t scan_en = bt_receiver_mode ? 0x03 : 0x02;
    run_cmd_sync(0x0C1A, &scan_en, 1);     /* HCI_Write_Scan_Enable */

    bt_log("MT6572 Bluetooth Radio initialized and discoverable as 'Innioasis Y1'!\n");
    return true;
}

/* ============================================================================
 * Background Bluetooth Worker Thread (HCI Rx + A2DP RTP Media Tx)
 * ============================================================================ */
static void drain_a2dp_aac_and_transmit(void)
{
    if (!a2dp_aac_ready || !a2dp_aac_handle)
        return;

    const size_t samples_per_frame = 1024;
    uint64_t frame_us = (aac_sample_rate_hz > 0) ? ((uint64_t)samples_per_frame * 1000000ULL) / aac_sample_rate_hz : 23220ULL;
    if (frame_us < 10000ULL) frame_us = 10000ULL;
    uint64_t now_us = bt_monotonic_us();
    if (next_a2dp_tx_us == 0 || now_us > next_a2dp_tx_us + 60000ULL)
        next_a2dp_tx_us = now_us;

    int pkts_sent = 0;
    while (pkts_sent < 2 && acl_inflight < acl_max_pkts)
    {
        if (now_us < next_a2dp_tx_us)
            break;
        size_t r = pcm_ring_r;
        size_t w = pcm_ring_w;
        size_t avail = (w - r) & (PCM_RING_SAMPLES - 1);
        if (avail < samples_per_frame)
            break;

        static int16_t aac_pcm[1024 * 2];
        if (aac_channels == 1) {
            for (size_t s = 0; s < samples_per_frame; s++) {
                size_t idx = ((r + s) & (PCM_RING_SAMPLES - 1)) * 2;
                aac_pcm[s] = (int16_t)(((int32_t)pcm_ring[idx] + (int32_t)pcm_ring[idx + 1]) >> 1);
            }
        } else {
            size_t r_idx = r & (PCM_RING_SAMPLES - 1);
            size_t first = PCM_RING_SAMPLES - r_idx;
            if (first >= samples_per_frame) {
                memcpy(aac_pcm, &pcm_ring[r_idx * 2], samples_per_frame * 2 * sizeof(int16_t));
            } else {
                memcpy(aac_pcm, &pcm_ring[r_idx * 2], first * 2 * sizeof(int16_t));
                memcpy(&aac_pcm[first * 2], &pcm_ring[0], (samples_per_frame - first) * 2 * sizeof(int16_t));
            }
        }

        static uint8_t rtp_pkt[1600];
        rtp_pkt[0]  = 0x80; /* RTP v2 */
        rtp_pkt[1]  = 0xE0; /* Marker=1, Payload type 96 */
        rtp_pkt[2]  = (uint8_t)(rtp_seq_num >> 8);
        rtp_pkt[3]  = (uint8_t)(rtp_seq_num & 0xFF);
        rtp_pkt[4]  = (uint8_t)(rtp_timestamp >> 24);
        rtp_pkt[5]  = (uint8_t)(rtp_timestamp >> 16);
        rtp_pkt[6]  = (uint8_t)(rtp_timestamp >> 8);
        rtp_pkt[7]  = (uint8_t)(rtp_timestamp & 0xFF);
        rtp_pkt[8]  = 0x00;
        rtp_pkt[9]  = 0x00;
        rtp_pkt[10] = 0x00;
        rtp_pkt[11] = 0x01; /* SSRC = 1 */

        AACENC_BufDesc in_buf = { 0 }, out_buf = { 0 };
        AACENC_InArgs in_args = { 0 };
        AACENC_OutArgs out_args = { 0 };
        void *in_ptr = aac_pcm;
        int in_id = IN_AUDIO_DATA;
        int in_size = (int)(samples_per_frame * aac_channels * sizeof(int16_t));
        int in_elem = (int)sizeof(int16_t);
        in_buf.numBufs = 1;
        in_buf.bufs = &in_ptr;
        in_buf.bufferIdentifiers = &in_id;
        in_buf.bufSizes = &in_size;
        in_buf.bufElSizes = &in_elem;
        in_args.numInSamples = (INT)(samples_per_frame * aac_channels);

        void *out_ptr = &rtp_pkt[12];
        int out_id = OUT_BITSTREAM_DATA;
        int out_size = (int)(sizeof(rtp_pkt) - 12);
        int out_elem = 1;
        out_buf.numBufs = 1;
        out_buf.bufs = &out_ptr;
        out_buf.bufferIdentifiers = &out_id;
        out_buf.bufSizes = &out_size;
        out_buf.bufElSizes = &out_elem;

        if (aacEncEncode(a2dp_aac_handle, &in_buf, &out_buf, &in_args, &out_args) != AACENC_OK)
            break;

        size_t latm_len = (size_t)out_args.numOutBytes;
        if (latm_len == 0) {
            pcm_ring_r = (r + samples_per_frame) & (PCM_RING_SAMPLES - 1);
            continue;
        }

        if ((12 + latm_len) > remote_med_mtu) {
            /* Never exceed remote L2CAP Media MTU (prevents sink crash on e.g. Pixel Buds Pro) */
            pcm_ring_r = (r + samples_per_frame) & (PCM_RING_SAMPLES - 1);
            rtp_timestamp += (uint32_t)samples_per_frame;
            next_a2dp_tx_us += frame_us;
            continue;
        }

        if (l2cap_send_pdu(cid_avdtp_med_remote, rtp_pkt, (uint16_t)(12 + latm_len)) < 0)
            break;

        pcm_ring_r = (r + samples_per_frame) & (PCM_RING_SAMPLES - 1);
        rtp_seq_num++;
        rtp_timestamp += (uint32_t)samples_per_frame;
        next_a2dp_tx_us += frame_us;
        pkts_sent++;
    }
}

static void drain_a2dp_pcm_and_transmit(void)
{
    if (bt_receiver_mode || !a2dp_streaming ||
        cid_avdtp_med_remote == 0 || acl_handle == 0xFFFF)
        return;

    if (a2dp_active_codec == INNI_BT_CODEC_AAC) {
        drain_a2dp_aac_and_transmit();
        return;
    }

    if (!a2dp_sbc_ready)
        return;

    size_t codesize = sbc_get_codesize(&a2dp_sbc);
    if (codesize == 0 || codesize > 1024)
        codesize = 512;

    size_t samples_per_frame = codesize >> 2; /* 16-bit stereo = 4 bytes per sample */

    size_t framelen = sbc_get_frame_length(&a2dp_sbc);
    uint16_t sbc_mtu = (remote_med_mtu >= 64) ? remote_med_mtu : 672;
    int frames_per_pkt = (framelen > 0 && sbc_mtu > 13) ? (int)((sbc_mtu - 13) / framelen) : 5;
    if (frames_per_pkt > 7) frames_per_pkt = 7;
    if (frames_per_pkt < 1) frames_per_pkt = 1;

    size_t samples_per_pkt = samples_per_frame * frames_per_pkt;
    unsigned long sr = a2dp_sample_rate();
    uint64_t pkt_us = (sr > 0) ? ((uint64_t)samples_per_pkt * 1000000ULL) / sr : 14512ULL;
    if (pkt_us < 2000ULL) pkt_us = 2000ULL;
    uint64_t now_us = bt_monotonic_us();
    if (next_a2dp_tx_us == 0 || now_us > next_a2dp_tx_us + 50000ULL)
        next_a2dp_tx_us = now_us;

    int pkts_sent = 0;
    while (pkts_sent < 3 && acl_inflight < acl_max_pkts)
    {
        if (now_us < next_a2dp_tx_us)
            break;
        size_t r = pcm_ring_r;
        size_t w = pcm_ring_w;
        size_t avail = (w - r) & (PCM_RING_SAMPLES - 1);
        if (avail < samples_per_pkt)
            break;

        uint8_t rtp_pkt[1024];
        /* 12-byte RTP Header + 1-byte A2DP SBC Payload Header */
        rtp_pkt[0]  = 0x80; /* RTP v2 */
        rtp_pkt[1]  = 0x60; /* Payload type 96 (Dynamic) */
        rtp_pkt[2]  = (uint8_t)(rtp_seq_num >> 8);
        rtp_pkt[3]  = (uint8_t)(rtp_seq_num & 0xFF);
        rtp_pkt[4]  = (uint8_t)(rtp_timestamp >> 24);
        rtp_pkt[5]  = (uint8_t)(rtp_timestamp >> 16);
        rtp_pkt[6]  = (uint8_t)(rtp_timestamp >> 8);
        rtp_pkt[7]  = (uint8_t)(rtp_timestamp & 0xFF);
        rtp_pkt[8]  = 0x00;
        rtp_pkt[9]  = 0x00;
        rtp_pkt[10] = 0x00;
        rtp_pkt[11] = 0x01; /* SSRC = 1 */
        rtp_pkt[12] = 0; /* Updated with the number of successfully encoded frames */

        size_t pkt_len = 13;
        int encoded_frames = 0;
        for (int f = 0; f < frames_per_pkt; f++) {
            int16_t block_pcm[512];
            for (size_t s = 0; s < samples_per_frame; s++) {
                size_t idx = ((r + s) & (PCM_RING_SAMPLES - 1)) * 2;
                block_pcm[s * 2 + 0] = pcm_ring[idx + 0];
                block_pcm[s * 2 + 1] = pcm_ring[idx + 1];
            }
            r = (r + samples_per_frame) & (PCM_RING_SAMPLES - 1);

            ssize_t written = 0;
            ssize_t res = sbc_encode(&a2dp_sbc, block_pcm, codesize,
                                     &rtp_pkt[pkt_len], sizeof(rtp_pkt) - pkt_len, &written);
            if (res > 0 && written > 0) {
                pkt_len += (size_t)written;
                encoded_frames++;
            } else {
                bt_log("SBC encoder failed to produce a complete frame\n");
                break;
            }
        }

        if (encoded_frames == 0)
            break;

        rtp_pkt[12] = (uint8_t)encoded_frames;
        if (l2cap_send_pdu(cid_avdtp_med_remote, rtp_pkt, (uint16_t)pkt_len) < 0)
            break;

        pcm_ring_r = r;
        rtp_seq_num++;
        rtp_timestamp += (uint32_t)(samples_per_frame * encoded_frames);
        next_a2dp_tx_us += pkt_us;
        pkts_sent++;
    }
}

static void *bt_worker_thread(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -4);

    pthread_mutex_lock(&bt_mtx);
    load_paired_devices();
    bt_paired_devices_loaded = true;
    pthread_mutex_unlock(&bt_mtx);

    uint8_t rx_buf[2048];
    size_t rx_len = 0;

    while (1)
    {
        if (!bt_is_target_enabled())
        {
            if (stpbt_fd >= 0) {
                if (acl_handle != 0xFFFF) {
                    uint8_t disc[3] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8), 0x13 };
                    hci_send_cmd(0x0406, disc, 3);
                    usleep(50000);
                }
                pthread_mutex_lock(&stpbt_io_mtx);
                int fd_to_close = stpbt_fd;
                stpbt_fd = -1;
                pthread_mutex_unlock(&stpbt_io_mtx);
                if (fd_to_close >= 0) {
                    close(fd_to_close);
                    bt_clear_owner_file();
                    if (inni_kernel_is_nugget())
                        bt_rfkill_set_soft(true);
                    usleep(150000); /* 150ms settle delay for MT6572 kernel WMT driver */
                }
                reset_bt_session();
                pending_switch_connect = false;
                pending_override_connect = false;
                pending_override_ms = 0;
                pthread_mutex_lock(&bt_mtx);
                for (int i = 0; i < bt_num_devices; i++)
                    bt_devices[i].connected = false;
                pthread_mutex_unlock(&bt_mtx);
                if (bt_receiver_mode)
                    inni_audio_receiver_set_active(false, a2dp_sample_rate());
                else
                    inni_bt_audio_disconnect_hook();
                bt_state = INNI_BT_STATE_OFF;
                bt_log("Closed /dev/stpbt (MT6572 BT Radio powered down)\n");
            }
            bt_autoconnect_attempted = false;
            bt_autoconnect_retries = 0;
            bt_autoconnect_retry_ms = 0;
            bt_wait_until_enabled();
            continue;
        }

        if (stpbt_fd < 0)
        {
            bt_state = INNI_BT_STATE_INIT;
            rx_len = 0;
            if (!mt6572_bt_hw_open_and_init()) {
                bt_state = INNI_BT_STATE_ERROR;
                bt_set_target_enabled(false);
                continue;
            }
            bt_state = INNI_BT_STATE_IDLE;
        }

        bool receiver_autoconnect = bt_receiver_mode && bt_receiver_auto_connect;
        if (bt_paired_devices_loaded &&
            !bt_autoconnect_attempted &&
            !req_connect &&
            !req_connect_explicit &&
            !acl_connect_pending &&
            !pending_override_connect &&
            (!bt_receiver_mode || receiver_autoconnect))
        {
            uint8_t last_used[6];
            bool have_last_used = false;
            pthread_mutex_lock(&bt_mtx);
            for (int i = bt_num_devices - 1; i >= 0; i--) {
                if (bt_devices[i].paired) {
                    memcpy(last_used, bt_devices[i].bdaddr, sizeof(last_used));
                    have_last_used = true;
                    break;
                }
            }
            pthread_mutex_unlock(&bt_mtx);

            bt_autoconnect_attempted = true;
            if (have_last_used) {
                memcpy(req_connect_bdaddr, last_used, sizeof(last_used));
                req_connect = true;
                bt_log("Trying to reconnect the last-used paired device\n");
            }
        }

        if (bt_autoconnect_retry_ms != 0 && acl_handle == 0xFFFF &&
            !req_connect && !req_connect_explicit && !acl_connect_pending &&
            !pending_override_connect && !req_scan && bt_state == INNI_BT_STATE_IDLE) {
            uint32_t now_ms = bt_monotonic_ms();
            if ((int32_t)(now_ms - bt_autoconnect_retry_ms) >= 0) {
                bt_autoconnect_retry_ms = 0;
                req_connect = true;
                bt_log("Retrying reconnect to last-used paired device\n");
            }
        }

        /* Handle UI thread requests */
        if (req_disconnect) {
            req_disconnect = false;
            req_connect = false;
            req_connect_explicit = false;
            pending_switch_connect = false;
            pending_override_connect = false;
            pending_override_ms = 0;
            if (acl_handle != 0xFFFF) {
                uint8_t disc[3] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8), 0x13 };
                hci_send_cmd(0x0406, disc, 3); /* HCI_Disconnect */
            }
        }

        if (req_scan) {
            req_scan = false;
            resolving_names = false;
            bt_state = INNI_BT_STATE_SCANNING;
            /* GIAC LAP = 0x9E8B33, Inquiry Length = 8 (10.24s), Num_Responses = 0 */
            uint8_t inq[5] = { 0x33, 0x8B, 0x9E, 0x08, 0x00 };
            hci_send_cmd(0x0401, inq, 5);
            bt_log("Started HCI Inquiry scan (10.24s)...\n");
        }

        if (req_connect) {
            bool explicit_request = req_connect_explicit;
            req_connect = false;
            req_connect_explicit = false;
            if (explicit_request) {
                bt_autoconnect_attempted = true;
                bt_autoconnect_retries = 0;
                bt_autoconnect_retry_ms = 0;
                connect_retry_count = 0;
                connect_retry_at_ms = 0;
            }
            if (acl_handle != 0xFFFF &&
                !pending_switch_connect &&
                memcmp(active_bdaddr, req_connect_bdaddr, sizeof(active_bdaddr)) == 0)
                continue;

            if (acl_handle != 0xFFFF) {
                memcpy(pending_switch_bdaddr, req_connect_bdaddr,
                       sizeof(pending_switch_bdaddr));
                if (pending_switch_connect)
                    continue;

                pending_switch_connect = true;
                pending_switch_ms = bt_monotonic_ms();
                inni_bt_audio_disconnect_hook();
                uint8_t disc[3] = {
                    (uint8_t)(acl_handle & 0xFF),
                    (uint8_t)(acl_handle >> 8),
                    0x13
                };
                if (hci_send_cmd(0x0406, disc, sizeof(disc)) < 0) {
                    pending_switch_connect = false;
                    bt_state = INNI_BT_STATE_ERROR;
                    bt_log("Failed to disconnect before switching Bluetooth device\n");
                } else {
                    bt_state = INNI_BT_STATE_CONNECTING;
                    bt_log("Disconnecting current device before switching Bluetooth device\n");
                }
                continue;
            }

            if (acl_connect_pending) {
                if (memcmp(acl_connect_bdaddr, req_connect_bdaddr,
                           sizeof(acl_connect_bdaddr)) != 0 ||
                    pending_override_connect) {
                    memcpy(pending_override_bdaddr, req_connect_bdaddr,
                           sizeof(pending_override_bdaddr));
                    pending_override_connect = true;
                    if (pending_override_ms == 0) {
                        pending_override_ms = bt_monotonic_ms();
                        hci_send_cmd(0x0408, acl_connect_bdaddr, 6); /* HCI_Create_Connection_Cancel */
                        bt_log("Cancelling current connection attempt for selected Bluetooth device\n");
                    }
                }
                continue;
            }

            if (bt_state == INNI_BT_STATE_SCANNING) {
                hci_send_cmd(0x0402, NULL, 0); /* HCI_Inquiry_Cancel */
                usleep(80000);
            }
            if (ble_scanning) {
                uint8_t dis[2] = { 0x00, 0x00 };
                hci_send_cmd(0x200C, dis, sizeof(dis)); /* HCI_LE_Set_Scan_Enable = OFF */
                ble_scanning = false;
                usleep(30000);
            }
            if (resolving_names) {
                hci_send_cmd(0x041A, resolving_name_bdaddr, 6); /* HCI_Remote_Name_Request_Cancel */
                resolving_names = false;
                usleep(40000);
            }
            bt_state = INNI_BT_STATE_CONNECTING;
            avdtp_initiator = !bt_receiver_mode;

            uint8_t cc[13];
            memcpy(&cc[0], req_connect_bdaddr, 6);
            cc[6]  = 0x18; /* Packet_Type lo (DM1/DH1/DM3/DH3/DM5/DH5) */
            cc[7]  = 0xCC; /* Packet_Type hi */
            cc[8]  = 0x01; /* Page_Scan_Repetition_Mode R1 */
            cc[9]  = 0x00; /* Reserved */
            cc[10] = 0x00; /* Clock_Offset lo */
            cc[11] = 0x00; /* Clock_Offset hi */
            cc[12] = 0x01; /* Allow_Role_Switch */
            memcpy(acl_connect_bdaddr, req_connect_bdaddr, sizeof(acl_connect_bdaddr));
            acl_connect_pending = true;
            hci_send_cmd(0x0405, cc, 13); /* HCI_Create_Connection */
        }

        /* Drain PCM ringbuffer into A2DP SBC packets when streaming */
        drain_a2dp_pcm_and_transmit();

        /* Execute scheduled automatic reconnect retry on transient initial Page Timeout */
        if (connect_retry_at_ms != 0 && acl_handle == 0xFFFF && !req_connect) {
            uint32_t now_r = bt_monotonic_ms();
            if (now_r >= connect_retry_at_ms) {
                connect_retry_at_ms = 0;
                memcpy(req_connect_bdaddr, connect_retry_bdaddr, 6);
                req_connect = true;
            }
        }

        /* Coalesced, rate-limited AVRCP SetAbsoluteVolume TX on bt_worker_thread
         * so rapid 100-step Rockbox volume scrolls never flood AVCTP/ACL credits. */
        if (avrcp_vol_tx_pending && cid_avctp_remote != 0 && !bt_receiver_mode) {
            uint32_t now_v = bt_monotonic_ms();
            if (avrcp_vol_last_tx_ms == 0 || (now_v - avrcp_vol_last_tx_ms) >= 50) {
                pthread_mutex_lock(&bt_mtx);
                uint8_t v = avrcp_vol_tx_target;
                avrcp_vol_tx_pending = false;
                pthread_mutex_unlock(&bt_mtx);
                if ((int)v != avrcp_vol_last_sent) {
                    if (in_sniff_mode && acl_handle != 0xFFFF) {
                        in_sniff_mode = false;
                        uint8_t exit_sniff[2] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8) };
                        hci_send_cmd(0x0804, exit_sniff, 2);
                    }
                    avrcp_send_set_absolute_volume(v);
                    avrcp_vol_last_sent = (int)v;
                    avrcp_vol_last_tx_ms = now_v;
                }
            }
        }

        if (bt_receiver_mode && cid_avctp_remote != 0 && !inni_display_is_early_suspended()) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint32_t now_ms = (uint32_t)(now.tv_sec * 1000 +
                                         now.tv_nsec / 1000000);
            uint32_t poll_iv_ms = 1000U;
            if (receiver_metadata_request_pending &&
                now_ms - last_receiver_metadata_query_ms >= 1500)
                receiver_metadata_request_pending = false;
            if (receiver_play_status_request_pending &&
                now_ms - last_receiver_play_status_query_ms >= 1500)
                receiver_play_status_request_pending = false;
            if (!receiver_metadata_request_pending &&
                (last_receiver_metadata_query_ms == 0 ||
                 now_ms - last_receiver_metadata_query_ms >= poll_iv_ms))
                request_receiver_metadata();
            if (!receiver_play_status_request_pending &&
                (last_receiver_play_status_query_ms == 0 ||
                 now_ms - last_receiver_play_status_query_ms >= poll_iv_ms))
                request_receiver_play_status();
        }

        /* Timeout fallback if old device never completes HCI_Disconnect during device switch */
        if (pending_switch_connect && pending_switch_ms != 0 &&
            (bt_monotonic_ms() - pending_switch_ms) >= 3000) {
            bt_log("Disconnect timed out during device switch; forcing switch to new audio device\n");
            pending_switch_connect = false;
            pending_switch_ms = 0;
            reset_bt_session();
            memcpy(req_connect_bdaddr, pending_switch_bdaddr, sizeof(req_connect_bdaddr));
            req_connect = true;
        }

        /* Timeout fallback if HCI_Create_Connection_Cancel never completes */
        if (pending_override_connect && pending_override_ms != 0 &&
            (bt_monotonic_ms() - pending_override_ms) >= 11500) {
            bt_log("Connection cancel timed out; forcing selected Bluetooth device\n");
            pending_override_connect = false;
            pending_override_ms = 0;
            acl_connect_pending = false;
            connect_retry_count = 0;
            connect_retry_at_ms = 0;
            bt_autoconnect_attempted = true;
            bt_autoconnect_retries = 0;
            bt_autoconnect_retry_ms = 0;
            reset_bt_session();
            memcpy(req_connect_bdaddr, pending_override_bdaddr, sizeof(req_connect_bdaddr));
            req_connect_explicit = true;
            req_connect = true;
            bt_state = INNI_BT_STATE_CONNECTING;
        }

        /* If an incoming connection on first boot did not start A2DP signaling
         * on its own, proactively open AVDTP / send AVDTP_DISCOVER so codec
         * negotiation and audio streaming start reliably. */
        if (acl_handle != 0xFFFF && !bt_receiver_mode && !a2dp_streaming &&
            !req_connect && !req_scan && !resolving_names) {
            uint32_t now_ms = bt_monotonic_ms();
            if (cid_avdtp_sig_remote == 0 && !avdtp_sig_conn_requested &&
                acl_connect_ms != 0 &&
                ((!acl_auth_pending && !acl_enc_pending && now_ms - acl_connect_ms >= 600) ||
                 (now_ms - acl_connect_ms >= 5000))) {
                acl_auth_pending = false;
                acl_enc_pending = false;
                avdtp_sig_conn_requested = true;
                avdtp_initiator = true;
                l2cap_send_conn_req(PSM_AVDTP, CID_AVDTP_SIG_LOCAL);
                bt_log("A2DP signaling idle after ACL connect; opening AVDTP\n");
            } else if (cid_avdtp_sig_remote == 0 && avdtp_sig_conn_requested &&
                       avdtp_sig_conn_retries < 2 && acl_connect_ms != 0 &&
                       now_ms - acl_connect_ms >= (uint32_t)(3000 + avdtp_sig_conn_retries * 2500)) {
                avdtp_sig_conn_retries++;
                avdtp_initiator = true;
                l2cap_send_conn_req(PSM_AVDTP, CID_AVDTP_SIG_LOCAL);
                bt_log("AVDTP signaling connect retry\n");
            } else if (avdtp_sig_local_conf_done && avdtp_sig_remote_conf_done &&
                       !avdtp_discover_sent && avdtp_sig_ready_ms != 0 &&
                       now_ms - avdtp_sig_ready_ms >= 400) {
                avdtp_discover_sent = true;
                avdtp_discover_ms = now_ms;
                avdtp_initiator = true;
                avdtp_send_cmd(AVDTP_DISCOVER, NULL, 0);
                bt_log("A2DP signaling ready; sending AVDTP_DISCOVER\n");
            } else if (avdtp_sig_local_conf_done && avdtp_sig_remote_conf_done &&
                       avdtp_discover_sent && !avdtp_endpoint_configured &&
                       avdtp_discover_retries < 4 && avdtp_discover_ms != 0 &&
                       now_ms - avdtp_discover_ms >= 2500) {
                avdtp_discover_retries++;
                avdtp_discover_ms = now_ms;
                avdtp_initiator = true;
                avdtp_send_cmd(AVDTP_DISCOVER, NULL, 0);
                bt_log("AVDTP codec negotiation stalled; retrying AVDTP_DISCOVER\n");
            } else if (!avdtp_endpoint_configured && avdtp_cap_query_ms != 0 &&
                       (best_sbc_seid != 0 || best_aac_seid != 0) &&
                       now_ms - avdtp_cap_query_ms >= 1200) {
                avdtp_cap_query_ms = 0;
                bt_log("AVDTP capability query timed out; configuring best discovered endpoint\n");
                avdtp_configure_best_endpoint();
            } else if (avdtp_endpoint_configured && cid_avdtp_med_remote == 0 &&
                       !avdtp_opening_media && avdtp_open_ms != 0 &&
                       now_ms - avdtp_open_ms >= 800) {
                avdtp_opening_media = true;
                avdtp_med_local_conf_done = false;
                avdtp_med_remote_conf_done = false;
                l2cap_send_conn_req(PSM_AVDTP, CID_AVDTP_MED_LOCAL);
                bt_log("Opening A2DP media channel after remote AVDTP_OPEN\n");
            } else if (avdtp_endpoint_configured && cid_avdtp_med_remote != 0 &&
                       avdtp_med_local_conf_done && avdtp_med_remote_conf_done) {
                if (a2dp_req_resume) {
                    a2dp_req_resume = false;
                    a2dp_idle_suspended = false;
                    avdtp_start_retries = 0;
                    avdtp_start_ms = now_ms;
                    if (in_sniff_mode && acl_handle != 0xFFFF) {
                        in_sniff_mode = false;
                        uint8_t exit_sniff[2] = { (uint8_t)(acl_handle & 0xFF), (uint8_t)(acl_handle >> 8) };
                        hci_send_cmd(0x0804, exit_sniff, 2);
                    }
                    uint8_t start_param[1] = { (uint8_t)(remote_seid << 2) };
                    avdtp_send_cmd(AVDTP_START, start_param, 1);
                    bt_log("Resuming A2DP stream on demand (AVDTP_START)\n");
                } else if (!a2dp_idle_suspended) {
                    uint32_t retry_interval = (avdtp_start_retries < 3) ? 2000U : 4000U;
                    if (avdtp_start_ms == 0 || now_ms - avdtp_start_ms >= retry_interval) {
                        avdtp_start_retries++;
                        avdtp_start_ms = now_ms;
                        if (avdtp_start_retries >= 6) {
                            /* Persistent failure to restart on existing media channel
                             * (e.g. TWS primary/secondary handover): re-discover & re-open. */
                            bt_log("AVDTP_START stalled after retries; resetting stream for re-negotiation\n");
                            avdtp_reset_stream_state(false);
                        } else {
                            uint8_t start_param[1] = { (uint8_t)(remote_seid << 2) };
                            avdtp_send_cmd(AVDTP_START, start_param, 1);
                            bt_log("Retrying AVDTP_START on open media channel\n");
                        }
                    }
                }
            }
        }

        /* Auto-suspend A2DP after 4s of idle silence in Source mode so the radio
         * can enter Sniff Mode, STP-PSM can gate BTIF/AP_DMA, and the SoC can sleep. */
        if (a2dp_streaming && !bt_receiver_mode &&
            acl_handle != 0xFFFF && cid_avdtp_sig_remote != 0 &&
            pcm_ring_r == pcm_ring_w) {
            uint32_t now_ms = bt_monotonic_ms();
            if (last_pcm_time_ms != 0 && (now_ms - last_pcm_time_ms) >= 4000U) {
                uint8_t susp_param[1] = { (uint8_t)(remote_seid << 2) };
                avdtp_send_cmd(AVDTP_SUSPEND, susp_param, 1);
                a2dp_streaming = false;
                a2dp_idle_suspended = true;
                avdtp_start_sent = false;
                avdtp_start_retries = 0;
                bt_state = INNI_BT_STATE_CONNECTED;
                bt_log("A2DP idle for 4s: sent AVDTP_SUSPEND for power saving\n");
            }
        }

        /* Periodic L2CAP Echo keepalive when connected & idle while awake so
         * speakers like Echo Show 8 do not drop idle ACL links; skip while
         * screen is off so the link can settle into Sniff Mode cleanly. */
        if (acl_handle != 0xFFFF && !bt_receiver_mode && !a2dp_streaming &&
            !in_sniff_mode && !req_connect && !req_scan && !resolving_names &&
            !inni_display_is_early_suspended()) {
            uint32_t now_ms = bt_monotonic_ms();
            if (acl_connect_ms != 0 && (now_ms - acl_connect_ms) >= 15000 &&
                (last_l2cap_echo_ms == 0 || (now_ms - last_l2cap_echo_ms) >= 20000)) {
                last_l2cap_echo_ms = now_ms;
                uint8_t echo_payload[4] = { 'N', 'U', 'G', 'G' };
                l2cap_send_sig(L2CAP_ECHO_REQ, l2cap_ident++, echo_payload, sizeof(echo_payload));
            }
        }

        /* Proactively open AVRCP (PSM_AVCTP) in Source mode if the headset has not
         * opened it on its own, so Absolute Volume & media keys always work. */
        if (acl_handle != 0xFFFF && !bt_receiver_mode &&
            cid_avctp_remote == 0 && !avctp_conn_requested &&
            !req_connect && !req_scan && !resolving_names &&
            acl_connect_ms != 0 && (bt_monotonic_ms() - acl_connect_ms) >= 900) {
            avctp_conn_requested = true;
            l2cap_send_conn_req(PSM_AVCTP, CID_AVCTP_LOCAL);
            bt_log("Opening AVRCP (AVCTP) channel for Absolute Volume & media controls\n");
        }

        /* Do not throttle receiver links, active media streams, or initial A2DP/AVRCP setup;
         * rate-limit Sniff Mode requests and reset backoff after 60s of idle so a single
         * transient sniff exit never locks out Sniff Mode for the entire session. */
        if (acl_handle != 0xFFFF && !bt_receiver_mode && !a2dp_streaming &&
            avdtp_endpoint_configured &&
            !in_sniff_mode && !req_connect && !req_scan && !resolving_names) {
            uint32_t now_ms = bt_monotonic_ms();
            if (sniff_exit_count > 0 && last_sniff_req_ms != 0 &&
                (now_ms - last_sniff_req_ms) >= 15000 &&
                (now_ms - last_pcm_time_ms) >= 15000) {
                sniff_exit_count = 0;
            }
            if (sniff_exit_count < 3 &&
                acl_connect_ms != 0 && (now_ms - acl_connect_ms) >= 7000 &&
                (now_ms - last_pcm_time_ms) >= 7000 &&
                (last_sniff_req_ms == 0 || (now_ms - last_sniff_req_ms) >= 10000) &&
                pcm_ring_r == pcm_ring_w) {
                last_sniff_req_ms = now_ms;
                in_sniff_mode = true;
                uint8_t sniff_cmd[10];
                sniff_cmd[0] = (uint8_t)(acl_handle & 0xFF);
                sniff_cmd[1] = (uint8_t)(acl_handle >> 8);
                sniff_cmd[2] = 0x20; sniff_cmd[3] = 0x03; /* Max Interval = 800 slots = 500ms */
                sniff_cmd[4] = 0x90; sniff_cmd[5] = 0x01; /* Min Interval = 400 slots = 250ms */
                sniff_cmd[6] = 0x08; sniff_cmd[7] = 0x00; /* Attempt = 8 slots */
                sniff_cmd[8] = 0x04; sniff_cmd[9] = 0x00; /* Timeout = 4 slots */
                hci_send_cmd(0x0803, sniff_cmd, 10);      /* HCI_Sniff_Mode */
                bt_log("Bluetooth idle: entered low-power Sniff Mode\n");
            }
        }

        /* Poll /dev/stpbt for incoming HCI events and ACL packets.
         * Paced timeout to minimize CPU wakeups:
         * - Active A2DP streaming: 12ms (matching ~14.5ms RTP packet durations)
         * - Connecting / scanning / resolving: 25ms (responsive UI/discovery)
         * - In low-power Sniff Mode: 200ms (matching 250-500ms radio sniff interval)
         * - Disconnected / Idle: 150ms (drops idle poll from 40Hz to ~6.6Hz)
         * - Connected but waiting to enter sniff: 50ms */
        int timeout_ms;
        if (req_connect || req_scan || resolving_names || pending_override_connect)
            timeout_ms = 25;
        else if (a2dp_streaming) {
            uint64_t now_us = bt_monotonic_us();
            if (next_a2dp_tx_us > now_us) {
                uint64_t rem_ms = (next_a2dp_tx_us - now_us + 999ULL) / 1000ULL;
                timeout_ms = (rem_ms > 30ULL) ? 30 : (rem_ms < 1ULL ? 1 : (int)rem_ms);
            } else if (acl_inflight >= acl_max_pkts) {
                /* Controller credit window full: wake immediately on Number_Of_Completed_Packets POLLIN */
                timeout_ms = 25;
            } else {
                /* Ring empty or waiting for next chunk: inni_bt_a2dp_write_pcm() wakes bt_wake_fd */
                timeout_ms = 20;
            }
        }
        else if (in_sniff_mode || acl_handle == 0xFFFF)
            timeout_ms = 5000;
        else
            timeout_ms = 500;

        if (bt_wake_fd < 0)
            bt_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

        struct pollfd pfds[2] = {
            { .fd = stpbt_fd, .events = POLLIN },
            { .fd = bt_wake_fd, .events = POLLIN },
        };
        int nfds = (bt_wake_fd >= 0) ? 2 : 1;
        int pr = poll(pfds, nfds, timeout_ms);
        if (pr > 0 && nfds == 2 && (pfds[1].revents & POLLIN)) {
            uint64_t drain = 0;
            (void)!read(bt_wake_fd, &drain, sizeof(drain));
        }
        if (pr > 0 && (pfds[0].revents & POLLIN))
        {
            ssize_t r = read(stpbt_fd, &rx_buf[rx_len], sizeof(rx_buf) - rx_len);
            if (r > 0) {
                rx_len += (size_t)r;
                size_t pos = 0;
                while (pos < rx_len) {
                    uint8_t ptype = rx_buf[pos];
                    if (ptype == HCI_PKT_EVT) {
                        if (pos + 3 > rx_len)
                            break;
                        size_t plen = 3 + rx_buf[pos + 2];
                        if (pos + plen > rx_len)
                            break;
                        handle_hci_event(&rx_buf[pos], plen);
                        pos += plen;
                    } else if (ptype == HCI_PKT_SCO) {
                        if (pos + 4 > rx_len)
                            break;
                        size_t dlen = (size_t)rx_buf[pos + 3];
                        size_t plen = 4 + dlen;
                        if (pos + plen > rx_len)
                            break;
                        handle_sco_packet(&rx_buf[pos], plen);
                        pos += plen;
                    } else if (ptype == HCI_PKT_ACL) {
                        if (pos + 5 > rx_len)
                            break;
                        size_t dlen = (size_t)rx_buf[pos + 3] | ((size_t)rx_buf[pos + 4] << 8);
                        size_t plen = 5 + dlen;
                        if (pos + plen > rx_len)
                            break;
                        handle_acl_packet(&rx_buf[pos], plen);
                        pos += plen;
                    } else {
                        /* Resync to next valid packet header */
                        pos++;
                    }
                }
                if (pos > 0) {
                    if (pos < rx_len)
                        memmove(&rx_buf[0], &rx_buf[pos], rx_len - pos);
                    rx_len -= pos;
                }
            }
        }
    }
    return NULL;
}

/* ============================================================================
 * Public API for Rockbox Settings, UI Menus, and PCM Sink (pcm-eac.c)
 * ============================================================================ */
void inni_bt_init(void)
{
    pthread_mutex_lock(&bt_mtx);
    if (!bt_thread_started) {
        bt_thread_started = true;
        pthread_create(&bt_thread, NULL, bt_worker_thread, NULL);
    }
    pthread_mutex_unlock(&bt_mtx);
}

void inni_bt_set_enabled(bool enable)
{
    inni_bt_init();
    bt_set_target_enabled(enable);
}

void inni_bt_set_receiver_mode(bool enable)
{
    inni_bt_init();
    if (enable == bt_receiver_mode)
        return;

    if (enable) {
        receiver_previous_bt_enabled = bt_is_target_enabled();
        bt_autoconnect_attempted = false;
        bt_receiver_mode = true;
        inni_audio_receiver_mode_set(true);
        inni_bt_set_enabled(true);
        if (acl_handle != 0xFFFF)
            inni_bt_disconnect();
    } else {
        bt_receiver_mode = false;
        bt_autoconnect_attempted = false;
        inni_audio_receiver_set_active(false, a2dp_sample_rate());
        inni_audio_receiver_mode_set(false);
        inni_bt_disconnect();
        inni_bt_set_enabled(receiver_previous_bt_enabled);
    }
}

bool inni_bt_is_receiver_mode(void)
{
    return bt_receiver_mode;
}

uint8_t inni_bt_receiver_get_play_status(void)
{
    pthread_mutex_lock(&bt_mtx);
    uint8_t status = receiver_play_status;
    pthread_mutex_unlock(&bt_mtx);
    return bt_receiver_mode ? status : 0;
}

uint32_t inni_bt_receiver_art_generation(void)
{
    pthread_mutex_lock(&bt_mtx);
    uint32_t generation = receiver_art_generation;
    pthread_mutex_unlock(&bt_mtx);
    return generation;
}

void inni_bt_get_receiver_metadata(char *title, size_t title_size,
                                 char *artist, size_t artist_size,
                                 char *album, size_t album_size)
{
    if (!bt_receiver_mode) {
        if (title && title_size > 0)
            title[0] = '\0';
        if (artist && artist_size > 0)
            artist[0] = '\0';
        if (album && album_size > 0)
            album[0] = '\0';
        return;
    }

    pthread_mutex_lock(&bt_mtx);
    copy_receiver_attribute(title, title_size, (const uint8_t *)receiver_title,
                            strlen(receiver_title));
    copy_receiver_attribute(artist, artist_size, (const uint8_t *)receiver_artist,
                            strlen(receiver_artist));
    copy_receiver_attribute(album, album_size, (const uint8_t *)receiver_album,
                            strlen(receiver_album));
    pthread_mutex_unlock(&bt_mtx);
}

void inni_bt_get_receiver_play_info(uint8_t *play_status, uint32_t *position_ms,
                                  uint32_t *duration_ms)
{
    if (!bt_receiver_mode) {
        if (play_status) *play_status = 0;
        if (position_ms) *position_ms = 0;
        if (duration_ms) *duration_ms = 0;
        return;
    }

    pthread_mutex_lock(&bt_mtx);
    if (play_status) *play_status = receiver_play_status;
    if (position_ms) *position_ms = receiver_position_ms;
    if (duration_ms) *duration_ms = receiver_duration_ms;
    pthread_mutex_unlock(&bt_mtx);
}

bool inni_bt_is_enabled(void)
{
    return bt_is_target_enabled();
}

enum inni_bt_state inni_bt_get_state(void)
{
    return bt_state;
}

const char *inni_bt_get_status_str(void)
{
    static char status_buf[80];
    switch (bt_state) {
        case INNI_BT_STATE_OFF:        return "Off";
        case INNI_BT_STATE_INIT:       return "Initializing...";
        case INNI_BT_STATE_IDLE:       return "Ready (Idle)";
        case INNI_BT_STATE_SCANNING:   return "Scanning...";
        case INNI_BT_STATE_CONNECTING: return "Connecting...";
        case INNI_BT_STATE_CONNECTED:
            snprintf(status_buf, sizeof(status_buf), "Connected: %s",
                     connected_name[0] ? connected_name : "Audio Device");
            return status_buf;
        case INNI_BT_STATE_STREAMING:
            snprintf(status_buf, sizeof(status_buf), "Streaming (%s): %s",
                     sbc_is_xq ? "SBC XQ" : "SBC",
                     connected_name[0] ? connected_name : "Audio Device");
            return status_buf;
        case INNI_BT_STATE_ERROR:      return "Hardware Error";
        default:                     return "Unknown";
    }
}

const char *inni_bt_get_connected_name(void)
{
    return connected_name;
}

int inni_bt_start_scan(void)
{
    if (!bt_is_target_enabled()) {
        inni_bt_set_enabled(true);
    }
    req_scan = true;
    return 0;
}

bool inni_bt_is_scanning(void)
{
    return (bt_state == INNI_BT_STATE_SCANNING) || req_scan || resolving_names;
}

int inni_bt_get_devices(struct inni_bt_device *out_devs, int max_devs)
{
    pthread_mutex_lock(&bt_mtx);
    int n = (bt_num_devices < max_devs) ? bt_num_devices : max_devs;
    if (n > 0 && out_devs)
        memcpy(out_devs, bt_devices, n * sizeof(struct inni_bt_device));
    pthread_mutex_unlock(&bt_mtx);
    return n;
}

int inni_bt_get_paired_devices(struct inni_bt_device *out_devs, int max_devs)
{
    pthread_mutex_lock(&bt_mtx);
    int count = 0;
    for (int i = 0; i < bt_num_devices && count < max_devs; i++) {
        if (bt_devices[i].paired) {
            if (out_devs)
                out_devs[count] = bt_devices[i];
            count++;
        }
    }
    pthread_mutex_unlock(&bt_mtx);
    return count;
}

int inni_bt_get_new_devices(struct inni_bt_device *out_devs, int max_devs)
{
    pthread_mutex_lock(&bt_mtx);
    int count = 0;
    for (int i = 0; i < bt_num_devices && count < max_devs; i++) {
        if (!bt_devices[i].paired) {
            if (out_devs)
                out_devs[count] = bt_devices[i];
            count++;
        }
    }
    pthread_mutex_unlock(&bt_mtx);
    return count;
}

int inni_bt_connect_device(const uint8_t bdaddr[6])
{
    if (!bt_is_target_enabled())
        inni_bt_set_enabled(true);
    memcpy(req_connect_bdaddr, bdaddr, 6);
    req_connect_explicit = true;
    req_connect = true;
    bt_wake_worker();
    return 0;
}

int inni_bt_connect_device_with_pin(const uint8_t bdaddr[6], const char *pin)
{
    if (!bt_is_target_enabled())
        inni_bt_set_enabled(true);

    pthread_mutex_lock(&bt_mtx);
    struct inni_bt_device *d = find_or_create_device(bdaddr);
    if (d && pin) {
        strncpy(d->pin, pin, sizeof(d->pin) - 1);
        d->pin[sizeof(d->pin) - 1] = '\0';
    }
    pthread_mutex_unlock(&bt_mtx);

    memcpy(req_connect_bdaddr, bdaddr, 6);
    req_connect_explicit = true;
    req_connect = true;
    bt_wake_worker();
    return 0;
}

void inni_bt_disconnect(void)
{
    req_disconnect = true;
    inni_bt_audio_disconnect_hook();
}

void inni_bt_forget_device(const uint8_t bdaddr[6])
{
    bool disconnect_needed = false;
    pthread_mutex_lock(&bt_mtx);
    for (int i = 0; i < bt_num_devices; i++) {
        if (memcmp(bt_devices[i].bdaddr, bdaddr, 6) == 0) {
            if (bt_devices[i].connected) {
                req_disconnect = true;
                disconnect_needed = true;
            }
            for (int j = i; j + 1 < bt_num_devices; j++)
                bt_devices[j] = bt_devices[j + 1];
            bt_num_devices--;
            save_paired_devices();
            break;
        }
    }
    pthread_mutex_unlock(&bt_mtx);
    if (disconnect_needed)
        inni_bt_audio_disconnect_hook();
}

void inni_bt_update_metadata(const char *title, const char *artist,
                       const char *album, uint32_t duration_ms,
                       uint32_t position_ms, uint8_t play_status)
{
    bool playback_changed;
    bool track_changed;
    pthread_mutex_lock(&bt_mtx);
    track_changed = strcmp(avrcp_title, title ? title : "") != 0 ||
                    strcmp(avrcp_artist, artist ? artist : "") != 0 ||
                    strcmp(avrcp_album, album ? album : "") != 0;
    strncpy(avrcp_title, title ? title : "", sizeof(avrcp_title) - 1);
    avrcp_title[sizeof(avrcp_title) - 1] = '\0';
    strncpy(avrcp_artist, artist ? artist : "", sizeof(avrcp_artist) - 1);
    avrcp_artist[sizeof(avrcp_artist) - 1] = '\0';
    strncpy(avrcp_album, album ? album : "", sizeof(avrcp_album) - 1);
    avrcp_album[sizeof(avrcp_album) - 1] = '\0';
    avrcp_duration_ms = duration_ms;
    avrcp_position_ms = position_ms;
    playback_changed = avrcp_play_status != play_status;
    avrcp_play_status = play_status;
    if (track_changed)
        avrcp_track_uid++;
    uint64_t track_uid = avrcp_track_uid;
    pthread_mutex_unlock(&bt_mtx);

    if (track_changed && avrcp_track_notify_pending &&
        cid_avctp_remote != 0)
    {
        uint8_t request[5] = { 0 };
        uint8_t params[9] = { 0x02 };
        request[0] = (uint8_t)((avrcp_track_notify_label & 0x0F) << 4);
        request[4] = avrcp_track_notify_subunit;
        for (int i = 0; i < 8; i++)
            params[1 + i] = (uint8_t)(track_uid >> (56 - i * 8));
        avrcp_track_notify_pending = false;
        send_avrcp_vendor_response(request, 0x0D, 0x31, params,
                                   sizeof(params));
    }

    if (playback_changed && avrcp_play_notify_pending &&
        cid_avctp_remote != 0)
    {
        uint8_t request[5] = { 0 };
        uint8_t params[2] = { 0x01, play_status };
        request[0] = (uint8_t)((avrcp_play_notify_label & 0x0F) << 4);
        request[4] = avrcp_play_notify_subunit;
        avrcp_play_notify_pending = false;
        send_avrcp_vendor_response(request, 0x0D, 0x31, params,
                                   sizeof(params));
    }

    if (avrcp_pos_notify_pending && cid_avctp_remote != 0 &&
        (track_changed || position_ms >= avrcp_last_notified_pos_ms + 1000 ||
         position_ms + 1000 <= avrcp_last_notified_pos_ms))
    {
        uint8_t request[5] = { 0 };
        uint8_t params[5] = {
            0x05,
            (uint8_t)(position_ms >> 24), (uint8_t)(position_ms >> 16),
            (uint8_t)(position_ms >> 8),  (uint8_t)position_ms
        };
        request[0] = (uint8_t)((avrcp_pos_notify_label & 0x0F) << 4);
        request[4] = avrcp_pos_notify_subunit;
        avrcp_pos_notify_pending = false;
        avrcp_last_notified_pos_ms = position_ms;
        send_avrcp_vendor_response(request, 0x0D, 0x31, params,
                                   sizeof(params));
    }
}

void inni_bt_set_volume_callback(void (*cb)(uint8_t abs_vol))
{
    pthread_mutex_lock(&bt_mtx);
    bt_vol_cb = cb;
    pthread_mutex_unlock(&bt_mtx);
}

uint8_t inni_bt_get_absolute_volume(void)
{
    pthread_mutex_lock(&bt_mtx);
    uint8_t vol = avrcp_abs_volume & 0x7F;
    pthread_mutex_unlock(&bt_mtx);
    return vol;
}

bool inni_bt_has_absolute_volume(void)
{
    return avrcp_remote_vol_supported && (cid_avctp_remote != 0);
}

int inni_bt_get_battery_percent(void)
{
    pthread_mutex_lock(&bt_mtx);
    int pct = bt_battery_pct;
    pthread_mutex_unlock(&bt_mtx);
    return pct;
}

bool inni_bt_get_airpods_battery(int *left_pct, int *right_pct, int *case_pct)
{
    pthread_mutex_lock(&bt_mtx);
    int l = bt_airpods_left_pct;
    int r = bt_airpods_right_pct;
    int c = bt_airpods_case_pct;
    pthread_mutex_unlock(&bt_mtx);
    if (left_pct) *left_pct = l;
    if (right_pct) *right_pct = r;
    if (case_pct) *case_pct = c;
    return (l >= 0 || r >= 0 || c >= 0);
}

bool inni_bt_set_absolute_volume(uint8_t abs_vol)
{
    uint8_t vol = abs_vol & 0x7F;
    pthread_mutex_lock(&bt_mtx);
    avrcp_abs_volume = vol;
    avrcp_vol_tx_target = vol;
    avrcp_vol_tx_pending = true;
    pthread_mutex_unlock(&bt_mtx);

    if (cid_avctp_remote == 0)
        return false;

    if (avrcp_vol_notify_pending) {
        uint8_t request[5] = { 0 };
        uint8_t params[2] = { 0x0D, vol };
        request[0] = (uint8_t)((avrcp_vol_notify_label & 0x0F) << 4);
        request[4] = avrcp_vol_notify_subunit;
        avrcp_vol_notify_pending = false;
        send_avrcp_vendor_response(request, 0x0D, 0x31, params, sizeof(params));
    }

    return true;
}

bool inni_bt_a2dp_is_streaming(void)
{
    return a2dp_streaming && (cid_avdtp_med_remote != 0);
}

static inline int16_t bt_soft_clamp(int16_t sample)
{
    if (sample > 31000) return 31000;
    if (sample < -31000) return -31000;
    return sample;
}

static int16_t bt_resample_linear(int16_t a, int16_t b, uint32_t fraction)
{
    int32_t value = (int32_t)a * (int32_t)(65536 - fraction) +
                    (int32_t)b * (int32_t)fraction;
    return bt_soft_clamp((int16_t)(value / 65536));
}

void inni_bt_a2dp_request_resume(void)
{
    if (!a2dp_streaming && a2dp_idle_suspended &&
        acl_handle != 0xFFFF && cid_avdtp_med_remote != 0) {
        a2dp_req_resume = true;
        bt_wake_worker();
    }
}

/* Called from pcm-eac.c worker thread with 16-bit signed stereo PCM */
void inni_bt_a2dp_write_pcm(const void *buf, size_t bytes, unsigned long sampr)
{
    if (!buf || bytes < 4)
        return;
    if (!a2dp_streaming) {
        if (a2dp_idle_suspended && acl_handle != 0xFFFF && cid_avdtp_med_remote != 0) {
            a2dp_req_resume = true;
            bt_wake_worker();
        }
        return;
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    last_pcm_time_ms = (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);

    if (in_sniff_mode && acl_handle != 0xFFFF) {
        in_sniff_mode = false;
        uint8_t exit_sniff[2];
        exit_sniff[0] = (uint8_t)(acl_handle & 0xFF);
        exit_sniff[1] = (uint8_t)(acl_handle >> 8);
        hci_send_cmd(0x0804, exit_sniff, 2); /* HCI_Exit_Sniff_Mode */
    }

    const int16_t *src = (const int16_t *)buf;
    size_t in_frames = bytes >> 2;
    static int16_t a11y_tmp[2048];
    if (inni_a11y_audio_dsp_active() && in_frames > 0 && in_frames <= 1024) {
        memcpy(a11y_tmp, src, in_frames * 4);
        inni_a11y_process_pcm(a11y_tmp, in_frames);
        src = a11y_tmp;
    }
    size_t w = pcm_ring_w;
    size_t r = pcm_ring_r;

    unsigned long target_rate = a2dp_sample_rate();

    if (sampr == target_rate || sampr == 0) {
        pcm_resample_phase_fp = 0;
        pcm_resample_source_rate = sampr;
        pcm_resample_target_rate = target_rate;
        for (size_t i = 0; i < in_frames; i++) {
            if (((w - r) & (PCM_RING_SAMPLES - 1)) >= PCM_RING_SAMPLES - 2)
                break;
            size_t idx = (w & (PCM_RING_SAMPLES - 1)) * 2;
            pcm_ring[idx + 0] = bt_soft_clamp(src[i * 2 + 0]);
            pcm_ring[idx + 1] = bt_soft_clamp(src[i * 2 + 1]);
            w = (w + 1) & (PCM_RING_SAMPLES - 1);
        }
    } else {
        /* Preserve fractional phase across PCM blocks to avoid sample-rate drift. */
        if (pcm_resample_source_rate != sampr ||
            pcm_resample_target_rate != target_rate) {
            pcm_resample_phase_fp = 0;
            pcm_resample_source_rate = sampr;
            pcm_resample_target_rate = target_rate;
        }
        uint32_t step_fp = (uint32_t)(((uint64_t)sampr << 16) / target_rate);
        uint64_t pos_fp = pcm_resample_phase_fp;
        uint64_t block_end_fp = (uint64_t)in_frames << 16;
        while (pos_fp < block_end_fp) {
            if (((w - r) & (PCM_RING_SAMPLES - 1)) >= PCM_RING_SAMPLES - 2)
                break;
            size_t s_idx = (pos_fp >> 16) * 2;
            size_t next_s_idx = s_idx + 2;
            if (next_s_idx >= in_frames * 2)
                next_s_idx = s_idx;
            uint32_t fraction = (uint32_t)(pos_fp & 0xFFFF);
            size_t d_idx = (w & (PCM_RING_SAMPLES - 1)) * 2;
            pcm_ring[d_idx + 0] = bt_resample_linear(src[s_idx + 0],
                                                     src[next_s_idx + 0],
                                                     fraction);
            pcm_ring[d_idx + 1] = bt_resample_linear(src[s_idx + 1],
                                                     src[next_s_idx + 1],
                                                     fraction);
            w = (w + 1) & (PCM_RING_SAMPLES - 1);
            pos_fp += step_fp;
        }
        pcm_resample_phase_fp = pos_fp >= block_end_fp ?
                                pos_fp - block_end_fp : 0;
    }
    size_t old_avail = (pcm_ring_w - r) & (PCM_RING_SAMPLES - 1);
    size_t new_avail = (w - r) & (PCM_RING_SAMPLES - 1);
    pcm_ring_w = w;
    if (old_avail < 1024 && new_avail >= 512)
        bt_wake_worker();
}

size_t inni_bt_a2dp_get_ring_free(void)
{
    size_t w = pcm_ring_w;
    size_t r = pcm_ring_r;
    size_t used = (w - r) & (PCM_RING_SAMPLES - 1);
    if (used >= PCM_RING_SAMPLES - 2)
        return 0;
    return (PCM_RING_SAMPLES - 2) - used;
}


bool inni_bt_poll_connection_notify(bool *connected, char *name_buf, size_t name_sz)
{
    static int prev_connected = 0;
    static char last_name[64] = "";

    bool now_connected = (acl_handle != 0xFFFF) ||
                         (bt_state == INNI_BT_STATE_CONNECTED) ||
                         (bt_state == INNI_BT_STATE_STREAMING);

    if (now_connected && connected_name[0])
    {
        snprintf(last_name, sizeof(last_name), "%s", connected_name);
    }

    if ((int)now_connected != prev_connected)
    {
        prev_connected = (int)now_connected;
        if (connected)
            *connected = now_connected;
        if (name_buf && name_sz > 0)
        {
            const char *src = now_connected
                ? (connected_name[0] ? connected_name : last_name)
                : last_name;
            snprintf(name_buf, name_sz, "%s", src);
        }
        if (!now_connected)
            last_name[0] = '\0';
        return true;
    }
    return false;
}

bool inni_bt_is_connected(void)
{
    return (acl_handle != 0xFFFF);
}

void inni_bt_start_mic(void)
{
    if (acl_handle == 0xFFFF || stpbt_fd < 0)
        return;

    sco_recording_active = true;

    if (sco_handle == 0xFFFF) {
        uint8_t sco_cmd[17];
        sco_cmd[0] = (uint8_t)(acl_handle & 0xFF);
        sco_cmd[1] = (uint8_t)(acl_handle >> 8);
        sco_cmd[2] = 0x40; sco_cmd[3] = 0x1F; sco_cmd[4] = 0x00; sco_cmd[5] = 0x00;
        sco_cmd[6] = 0x40; sco_cmd[7] = 0x1F; sco_cmd[8] = 0x00; sco_cmd[9] = 0x00;
        sco_cmd[10] = 0xFF; sco_cmd[11] = 0xFF;
        sco_cmd[12] = 0x60; sco_cmd[13] = 0x00;
        sco_cmd[14] = 0x01;
        sco_cmd[15] = 0x88; sco_cmd[16] = 0x03;
        hci_send_cmd(0x0428, sco_cmd, 17);
        bt_log("[bt-y1] Requested SCO voice link for microphone capture\n");
    }
}

void inni_bt_stop_mic(void)
{
    sco_recording_active = false;
    if (sco_handle != 0xFFFF && stpbt_fd >= 0) {
        uint8_t disc[3];
        disc[0] = (uint8_t)(sco_handle & 0xFF);
        disc[1] = (uint8_t)(sco_handle >> 8);
        disc[2] = 0x13;
        hci_send_cmd(0x0406, disc, 3);
        sco_handle = 0xFFFF;
        bt_log("[bt-y1] Closed SCO voice link\n");
    }
    pthread_mutex_lock(&bt_mic_mtx);
    bt_mic_ring_read = 0;
    bt_mic_ring_write = 0;
    pthread_mutex_unlock(&bt_mic_mtx);
}

ssize_t inni_bt_read_mic_pcm(void *out_buf, size_t max_bytes)
{
    if (!out_buf || max_bytes < 4)
        return 0;

    if (sco_handle == 0xFFFF && acl_handle != 0xFFFF && !bt_receiver_mode && sco_recording_active) {
        inni_bt_start_mic();
    }

    size_t frames_requested = max_bytes / (2 * sizeof(int16_t));
    int16_t *dst = (int16_t *)out_buf;
    size_t frames_read = 0;

    pthread_mutex_lock(&bt_mic_mtx);
    while (frames_read < frames_requested && bt_mic_ring_read != bt_mic_ring_write) {
        dst[frames_read * 2]     = bt_mic_pcm_ring[bt_mic_ring_read * 2];
        dst[frames_read * 2 + 1] = bt_mic_pcm_ring[bt_mic_ring_read * 2 + 1];
        bt_mic_ring_read = (bt_mic_ring_read + 1) % INNI_BT_MIC_RING_FRAMES;
        frames_read++;
    }
    pthread_mutex_unlock(&bt_mic_mtx);

    if (frames_read > 0)
        return (ssize_t)(frames_read * 2 * sizeof(int16_t));

    return 0;
}

/* ============================================================================
 * Public Multi-Device & BLE (Bluetooth 4.0 LE) APIs
 * ============================================================================ */

int inni_bt_get_connected_devices(struct inni_bt_conn_info *out_conns, int max_conns)
{
    if (!out_conns || max_conns <= 0)
        return 0;

    int count = 0;
    pthread_mutex_lock(&bt_mtx);
    if (acl_handle != 0xFFFF && count < max_conns) {
        memset(&out_conns[count], 0, sizeof(out_conns[count]));
        memcpy(out_conns[count].bdaddr, active_bdaddr, 6);
        strncpy(out_conns[count].name, connected_name, sizeof(out_conns[count].name) - 1);
        out_conns[count].handle = acl_handle;
        out_conns[count].is_le = false;
        out_conns[count].is_audio = true;
        count++;
    }
    for (int i = 0; i < INNI_BT_MAX_CONNECTIONS && count < max_conns; i++) {
        if (!aux_conns[i].active)
            continue;
        memset(&out_conns[count], 0, sizeof(out_conns[count]));
        memcpy(out_conns[count].bdaddr, aux_conns[i].bdaddr, 6);
        strncpy(out_conns[count].name, aux_conns[i].name, sizeof(out_conns[count].name) - 1);
        out_conns[count].handle = aux_conns[i].handle;
        out_conns[count].is_le = aux_conns[i].is_le;
        out_conns[count].addr_type = aux_conns[i].addr_type;
        out_conns[count].is_audio = false;
        count++;
    }
    pthread_mutex_unlock(&bt_mtx);
    return count;
}

int inni_bt_get_connected_count(void)
{
    int count = 0;
    pthread_mutex_lock(&bt_mtx);
    if (acl_handle != 0xFFFF)
        count++;
    for (int i = 0; i < INNI_BT_MAX_CONNECTIONS; i++) {
        if (aux_conns[i].active)
            count++;
    }
    pthread_mutex_unlock(&bt_mtx);
    return count;
}

int inni_bt_connect_aux_device(const uint8_t bdaddr[6])
{
    if (!bdaddr || stpbt_fd < 0)
        return -1;
    uint8_t cmd[13];
    memcpy(&cmd[0], bdaddr, 6);
    cmd[6]  = 0x18; cmd[7]  = 0xCC; /* Packet type: DM1/DH1/DM3/DH3/DM5/DH5 */
    cmd[8]  = 0x02;                 /* Page Scan Repetition Mode R2 */
    cmd[9]  = 0x00;                 /* Reserved */
    cmd[10] = 0x00; cmd[11] = 0x00; /* Clock offset */
    cmd[12] = 0x01;                 /* Allow role switch */
    return hci_send_cmd(0x0405, cmd, sizeof(cmd)); /* HCI_Create_Connection */
}

void inni_bt_disconnect_device(const uint8_t bdaddr[6])
{
    if (!bdaddr || stpbt_fd < 0)
        return;

    uint16_t h = 0xFFFF;
    pthread_mutex_lock(&bt_mtx);
    if (acl_handle != 0xFFFF && memcmp(active_bdaddr, bdaddr, 6) == 0) {
        h = acl_handle;
    } else {
        struct bt_aux_conn *aux = aux_conn_find_by_bdaddr(bdaddr);
        if (aux)
            h = aux->handle;
    }
    pthread_mutex_unlock(&bt_mtx);

    if (h != 0xFFFF) {
        uint8_t disc[3] = {
            (uint8_t)(h & 0xFF), (uint8_t)(h >> 8), 0x13 /* Remote User Terminated */
        };
        hci_send_cmd(0x0406, disc, sizeof(disc));
    }
}

int inni_bt_ble_start_scan(void)
{
    if (stpbt_fd < 0 || (a2dp_streaming && !bt_receiver_mode))
        return -1;

    pthread_mutex_lock(&bt_mtx);
    /* Preserve already-connected BLE devices, clear stale scan entries */
    int kept = 0;
    for (int i = 0; i < ble_num_devices; i++) {
        if (ble_devices[i].connected) {
            if (kept != i)
                ble_devices[kept] = ble_devices[i];
            kept++;
        }
    }
    ble_num_devices = kept;
    pthread_mutex_unlock(&bt_mtx);

    /* HCI_LE_Set_Scan_Parameters (0x200B): Active scan (0x01), interval 60ms (0x0060), window 30ms (0x0030) */
    uint8_t params[7] = { 0x01, 0x60, 0x00, 0x30, 0x00, 0x00, 0x00 };
    hci_send_cmd(0x200B, params, sizeof(params));

    /* HCI_LE_Set_Scan_Enable (0x200C): Enable = 1, Filter_Duplicates = 1 */
    uint8_t en[2] = { 0x01, 0x01 };
    int rc = hci_send_cmd(0x200C, en, sizeof(en));
    if (rc == 0)
        ble_scanning = true;
    return rc;
}

void inni_bt_ble_stop_scan(void)
{
    if (stpbt_fd < 0)
        return;
    uint8_t dis[2] = { 0x00, 0x00 };
    hci_send_cmd(0x200C, dis, sizeof(dis));
    ble_scanning = false;
}

bool inni_bt_ble_is_scanning(void)
{
    return ble_scanning;
}

int inni_bt_ble_get_devices(struct inni_bt_ble_device *out_devs, int max_devs)
{
    if (!out_devs || max_devs <= 0)
        return 0;
    pthread_mutex_lock(&bt_mtx);
    int n = ble_num_devices < max_devs ? ble_num_devices : max_devs;
    if (n > 0)
        memcpy(out_devs, ble_devices, (size_t)n * sizeof(*out_devs));
    pthread_mutex_unlock(&bt_mtx);
    return n;
}

int inni_bt_ble_connect(const uint8_t bdaddr[6], uint8_t addr_type)
{
    if (!bdaddr || stpbt_fd < 0)
        return -1;

    if (ble_scanning)
        inni_bt_ble_stop_scan();

    memcpy(ble_connecting_bdaddr, bdaddr, 6);
    ble_connecting_addr_type = addr_type;
    ble_connecting = true;

    /* HCI_LE_Create_Connection (0x200D) */
    uint8_t cmd[25] = {
        0x60, 0x00,       /* LE_Scan_Interval: 60ms */
        0x30, 0x00,       /* LE_Scan_Window: 30ms */
        0x00,             /* Initiator_Filter_Policy: Use Peer Address */
        addr_type,        /* Peer_Address_Type */
        bdaddr[0], bdaddr[1], bdaddr[2], bdaddr[3], bdaddr[4], bdaddr[5],
        0x00,             /* Own_Address_Type: Public */
        0x18, 0x00,       /* Conn_Interval_Min: 30ms */
        0x28, 0x00,       /* Conn_Interval_Max: 50ms */
        0x00, 0x00,       /* Conn_Latency: 0 */
        0xC8, 0x00,       /* Supervision_Timeout: 2000ms */
        0x00, 0x00,       /* Minimum_CE_Length */
        0x00, 0x00        /* Maximum_CE_Length */
    };
    return hci_send_cmd(0x200D, cmd, sizeof(cmd));
}

void inni_bt_ble_disconnect(const uint8_t bdaddr[6])
{
    inni_bt_disconnect_device(bdaddr);
}

bool inni_bt_ble_gatt_write(const uint8_t bdaddr[6], uint16_t handle,
                          const uint8_t *data, size_t len, bool without_response)
{
    if (!bdaddr || !data || len == 0 || len > 180)
        return false;

    uint16_t conn_h = 0xFFFF;
    pthread_mutex_lock(&bt_mtx);
    struct bt_aux_conn *aux = aux_conn_find_by_bdaddr(bdaddr);
    if (aux && aux->is_le)
        conn_h = aux->handle;
    pthread_mutex_unlock(&bt_mtx);

    if (conn_h == 0xFFFF)
        return false;

    uint8_t pdu[184];
    pdu[0] = without_response ? 0x52 : 0x12; /* Write Command vs Write Request */
    pdu[1] = (uint8_t)(handle & 0xFF);
    pdu[2] = (uint8_t)(handle >> 8);
    memcpy(&pdu[3], data, len);
    return l2cap_send_pdu_handle(conn_h, CID_ATT_FIXED, true, pdu, (uint16_t)(3 + len)) == 0;
}

bool inni_bt_ble_gatt_read(const uint8_t bdaddr[6], uint16_t handle)
{
    if (!bdaddr)
        return false;

    uint16_t conn_h = 0xFFFF;
    pthread_mutex_lock(&bt_mtx);
    struct bt_aux_conn *aux = aux_conn_find_by_bdaddr(bdaddr);
    if (aux && aux->is_le)
        conn_h = aux->handle;
    pthread_mutex_unlock(&bt_mtx);

    if (conn_h == 0xFFFF)
        return false;

    uint8_t pdu[3] = { 0x0A, (uint8_t)(handle & 0xFF), (uint8_t)(handle >> 8) };
    return l2cap_send_pdu_handle(conn_h, CID_ATT_FIXED, true, pdu, sizeof(pdu)) == 0;
}

void inni_bt_set_ble_notify_callback(void (*cb)(const uint8_t bdaddr[6],
                                              uint16_t handle,
                                              const uint8_t *data,
                                              size_t len))
{
    pthread_mutex_lock(&bt_mtx);
    bt_ble_notify_cb = cb;
    pthread_mutex_unlock(&bt_mtx);
}
