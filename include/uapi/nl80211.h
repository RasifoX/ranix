/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* nl80211: the numbers of Linux's Wi-Fi configuration ABI over generic
 * netlink, as wpa_supplicant, iwd, iw and NetworkManager send and parse them.
 * Only the numbers Ranix uses; each is the value of the same name in the
 * public header linux/nl80211.h (whose own licence is ISC-style permissive).
 * A number is a fact of the ABI, not a design: what Ranix does with each one
 * is in kernel/net/nl80211.c and docs/WIFI.md. */
#ifndef UAPI_NL80211_H
#define UAPI_NL80211_H

#define NL80211_ATTR_4ADDR                               83
#define NL80211_ATTR_ACK                                 92
#define NL80211_ATTR_AKM_SUITES                          76
#define NL80211_ATTR_AUTH_TYPE                           53
#define NL80211_ATTR_BEACON_HEAD                         14
#define NL80211_ATTR_BEACON_INTERVAL                     12
#define NL80211_ATTR_BEACON_TAIL                         15
#define NL80211_ATTR_BSS                                 47
#define NL80211_ATTR_BSSID                               245
#define NL80211_ATTR_CENTER_FREQ1                        160
#define NL80211_ATTR_CENTER_FREQ2                        161
#define NL80211_ATTR_CHANNEL_WIDTH                       159
#define NL80211_ATTR_CIPHER_SUITES                       57
#define NL80211_ATTR_CIPHER_SUITES_PAIRWISE              73
#define NL80211_ATTR_CIPHER_SUITE_GROUP                  74
#define NL80211_ATTR_CONTROL_PORT                        68
#define NL80211_ATTR_CONTROL_PORT_ETHERTYPE              102
#define NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT             103
#define NL80211_ATTR_CONTROL_PORT_OVER_NL80211           264
#define NL80211_ATTR_COOKIE                              88
#define NL80211_ATTR_CQM                                 94
#define NL80211_ATTR_CSA_IES                             185
#define NL80211_ATTR_DFS_CAC_TIME                        7
#define NL80211_ATTR_DFS_REGION                          146
#define NL80211_ATTR_DISCONNECTED_BY_AP                  71
#define NL80211_ATTR_DTIM_PERIOD                         13
#define NL80211_ATTR_DURATION                            87
#define NL80211_ATTR_EXTERNAL_AUTH_SUPPORT               261
#define NL80211_ATTR_EXT_FEATURES                        217
#define NL80211_ATTR_FEATURE_FLAGS                       143
#define NL80211_ATTR_FRAME                               51
#define NL80211_ATTR_FRAME_MATCH                         91
#define NL80211_ATTR_FRAME_TYPE                          101
#define NL80211_ATTR_FREQ_AFTER                          59
#define NL80211_ATTR_FREQ_BEFORE                         58
#define NL80211_ATTR_FREQ_RANGE_END                      3
#define NL80211_ATTR_FREQ_RANGE_MAX_BW                   4
#define NL80211_ATTR_FREQ_RANGE_START                    2
#define NL80211_ATTR_GENERATION                          46
#define NL80211_ATTR_HIDDEN_SSID                         126
#define NL80211_ATTR_IE                                  42
#define NL80211_ATTR_IE_ASSOC_RESP                       128
#define NL80211_ATTR_IE_PROBE_RESP                       127
#define NL80211_ATTR_IFINDEX                             3
#define NL80211_ATTR_IFNAME                              4
#define NL80211_ATTR_IFTYPE                              5
#define NL80211_ATTR_INTERFACE_COMBINATIONS              120
#define NL80211_ATTR_KEY                                 80
#define NL80211_ATTR_KEYS                                81
#define NL80211_ATTR_KEY_CIPHER                          9
#define NL80211_ATTR_KEY_DATA                            7
#define NL80211_ATTR_KEY_DEFAULT                         11
#define NL80211_ATTR_KEY_DEFAULT_MGMT                    40
#define NL80211_ATTR_KEY_IDX                             8
#define NL80211_ATTR_KEY_SEQ                             10
#define NL80211_ATTR_KEY_TYPE                            55
#define NL80211_ATTR_MAC                                 6
#define NL80211_ATTR_MAC_ADDRS                           166
#define NL80211_ATTR_MAX_AP_ASSOC_STA                    202
#define NL80211_ATTR_MAX_NUM_SCAN_SSIDS                  43
#define NL80211_ATTR_MAX_NUM_SCHED_SCAN_SSIDS            123
#define NL80211_ATTR_MAX_REMAIN_ON_CHANNEL_DURATION      111
#define NL80211_ATTR_MAX_SCAN_IE_LEN                     56
#define NL80211_ATTR_MEASUREMENT_DURATION                235
#define NL80211_ATTR_MEASUREMENT_DURATION_MANDATORY      236
#define NL80211_ATTR_MLO_LINKS                           312
#define NL80211_ATTR_PMK                                 254
#define NL80211_ATTR_PMKID                               85
#define NL80211_ATTR_POWER_RULE_MAX_ANT_GAIN             5
#define NL80211_ATTR_POWER_RULE_MAX_EIRP                 6
#define NL80211_ATTR_PREV_BSSID                          79
#define NL80211_ATTR_PRIVACY                             70
#define NL80211_ATTR_PROTOCOL_FEATURES                   173
#define NL80211_ATTR_PS_STATE                            93
#define NL80211_ATTR_REASON_CODE                         54
#define NL80211_ATTR_REG_ALPHA2                          33
#define NL80211_ATTR_REG_INITIATOR                       48
#define NL80211_ATTR_REG_RULES                           34
#define NL80211_ATTR_REG_RULE_FLAGS                      1
#define NL80211_ATTR_REG_TYPE                            49
#define NL80211_ATTR_REQ_IE                              77
#define NL80211_ATTR_RESP_IE                             78
#define NL80211_ATTR_RX_FRAME_TYPES                      100
#define NL80211_ATTR_SAE_DATA                            156
#define NL80211_ATTR_SAE_PASSWORD                        277
#define NL80211_ATTR_SCAN_FLAGS                          158
#define NL80211_ATTR_SCAN_FREQUENCIES                    44
#define NL80211_ATTR_SCAN_SSIDS                          45
#define NL80211_ATTR_SCAN_START_TIME_TSF                 233
#define NL80211_ATTR_SCAN_START_TIME_TSF_BSSID           234
#define NL80211_ATTR_SOCKET_OWNER                        204
#define NL80211_ATTR_SOFTWARE_IFTYPES                    121
#define NL80211_ATTR_SPLIT_WIPHY_DUMP                    174
#define NL80211_ATTR_SSID                                52
#define NL80211_ATTR_STATUS_CODE                         72
#define NL80211_ATTR_STA_FLAGS                           17
#define NL80211_ATTR_STA_FLAGS2                          67
#define NL80211_ATTR_STA_INFO                            21
#define NL80211_ATTR_STA_SUPPORTED_RATES                 19
#define NL80211_ATTR_SUPPORTED_COMMANDS                  50
#define NL80211_ATTR_SUPPORTED_IFTYPES                   32
#define NL80211_ATTR_SUPPORT_IBSS_RSN                    104
#define NL80211_ATTR_TIMED_OUT                           65
#define NL80211_ATTR_TX_FRAME_TYPES                      99
#define NL80211_ATTR_TX_NO_CCK_RATE                      135
#define NL80211_ATTR_USE_MFP                             66
#define NL80211_ATTR_WANT_1X_4WAY_HS                     257
#define NL80211_ATTR_WDEV                                153
#define NL80211_ATTR_WIPHY                               1
#define NL80211_ATTR_WIPHY_ANTENNA_AVAIL_RX              114
#define NL80211_ATTR_WIPHY_ANTENNA_AVAIL_TX              113
#define NL80211_ATTR_WIPHY_BANDS                         22
#define NL80211_ATTR_WIPHY_CHANNEL_TYPE                  39
#define NL80211_ATTR_WIPHY_COVERAGE_CLASS                89
#define NL80211_ATTR_WIPHY_FRAG_THRESHOLD                63
#define NL80211_ATTR_WIPHY_FREQ                          38
#define NL80211_ATTR_WIPHY_NAME                          2
#define NL80211_ATTR_WIPHY_RETRY_LONG                    62
#define NL80211_ATTR_WIPHY_RETRY_SHORT                   61
#define NL80211_ATTR_WIPHY_RTS_THRESHOLD                 64
#define NL80211_ATTR_WIPHY_SELF_MANAGED_REG              216
#define NL80211_ATTR_WIPHY_TX_POWER_LEVEL                98
#define NL80211_ATTR_WOWLAN_TRIGGERS_SUPPORTED           118
#define NL80211_ATTR_WPA_VERSIONS                        75

#define NL80211_AUTHTYPE_AUTOMATIC                       8
#define NL80211_AUTHTYPE_OPEN_SYSTEM                     0
#define NL80211_AUTHTYPE_SAE                             4
#define NL80211_AUTHTYPE_SHARED_KEY                      1

#define NL80211_BAND_2GHZ                                0
#define NL80211_BAND_5GHZ                                1
#define NL80211_BAND_ATTR_FREQS                          1
#define NL80211_BAND_ATTR_HT_CAPA                        4
#define NL80211_BAND_ATTR_RATES                          2

#define NL80211_BITRATE_ATTR_2GHZ_SHORTPREAMBLE          2
#define NL80211_BITRATE_ATTR_RATE                        1

#define NL80211_BSS_BEACON_IES                           11
#define NL80211_BSS_BEACON_INTERVAL                      4
#define NL80211_BSS_BEACON_TSF                           13
#define NL80211_BSS_BSSID                                1
#define NL80211_BSS_CAPABILITY                           5
#define NL80211_BSS_CHAN_WIDTH                           12
#define NL80211_BSS_FREQUENCY                            2
#define NL80211_BSS_INFORMATION_ELEMENTS                 6
#define NL80211_BSS_LAST_SEEN_BOOTTIME                   15
#define NL80211_BSS_PAD                                  16
#define NL80211_BSS_PARENT_BSSID                         18
#define NL80211_BSS_PARENT_TSF                           17
#define NL80211_BSS_PRESP_DATA                           14
#define NL80211_BSS_SEEN_MS_AGO                          10
#define NL80211_BSS_SIGNAL_MBM                           7
#define NL80211_BSS_SIGNAL_UNSPEC                        8
#define NL80211_BSS_STATUS                               9
#define NL80211_BSS_STATUS_ASSOCIATED                    1
#define NL80211_BSS_STATUS_AUTHENTICATED                 0
#define NL80211_BSS_STATUS_IBSS_JOINED                   2
#define NL80211_BSS_TSF                                  3

#define NL80211_CHAN_NO_HT                               0
#define NL80211_CHAN_WIDTH_20                            1
#define NL80211_CHAN_WIDTH_20_NOHT                       0

#define NL80211_CMD_ABORT_SCAN                           114
#define NL80211_CMD_ASSOCIATE                            38
#define NL80211_CMD_AUTHENTICATE                         37
#define NL80211_CMD_CONNECT                              46
#define NL80211_CMD_CONTROL_PORT_FRAME                   129
#define NL80211_CMD_CRIT_PROTOCOL_START                  98
#define NL80211_CMD_CRIT_PROTOCOL_STOP                   99
#define NL80211_CMD_DEAUTHENTICATE                       39
#define NL80211_CMD_DEL_INTERFACE                        8
#define NL80211_CMD_DEL_KEY                              12
#define NL80211_CMD_DEL_PMKSA                            53
#define NL80211_CMD_DEL_STATION                          20
#define NL80211_CMD_DEL_WIPHY                            4
#define NL80211_CMD_DISASSOCIATE                         40
#define NL80211_CMD_DISCONNECT                           48
#define NL80211_CMD_EXTERNAL_AUTH                        127
#define NL80211_CMD_FLUSH_PMKSA                          54
#define NL80211_CMD_FRAME                                59
#define NL80211_CMD_FRAME_TX_STATUS                      60
#define NL80211_CMD_GET_INTERFACE                        5
#define NL80211_CMD_GET_KEY                              9
#define NL80211_CMD_GET_POWER_SAVE                       62
#define NL80211_CMD_GET_PROTOCOL_FEATURES                95
#define NL80211_CMD_GET_REG                              31
#define NL80211_CMD_GET_SCAN                             32
#define NL80211_CMD_GET_STATION                          17
#define NL80211_CMD_GET_SURVEY                           50
#define NL80211_CMD_GET_WIPHY                            1
#define NL80211_CMD_GET_WOWLAN                           73
#define NL80211_CMD_NEW_INTERFACE                        7
#define NL80211_CMD_NEW_KEY                              11
#define NL80211_CMD_NEW_SCAN_RESULTS                     34
#define NL80211_CMD_NEW_STATION                          19
#define NL80211_CMD_NEW_WIPHY                            3
#define NL80211_CMD_NOTIFY_CQM                           64
#define NL80211_CMD_PORT_AUTHORIZED                      125
#define NL80211_CMD_PROBE_CLIENT                         84
#define NL80211_CMD_REGISTER_BEACONS                     85
#define NL80211_CMD_REGISTER_FRAME                       58
#define NL80211_CMD_REG_CHANGE                           36
#define NL80211_CMD_ROAM                                 47
#define NL80211_CMD_SCAN_ABORTED                         35
#define NL80211_CMD_SET_BSS                              25
#define NL80211_CMD_SET_CHANNEL                          65
#define NL80211_CMD_SET_CQM                              63
#define NL80211_CMD_SET_INTERFACE                        6
#define NL80211_CMD_SET_KEY                              10
#define NL80211_CMD_SET_MULTICAST_TO_UNICAST             121
#define NL80211_CMD_SET_PMKSA                            52
#define NL80211_CMD_SET_POWER_SAVE                       61
#define NL80211_CMD_SET_QOS_MAP                          104
#define NL80211_CMD_SET_REKEY_OFFLOAD                    79
#define NL80211_CMD_SET_STATION                          18
#define NL80211_CMD_SET_TX_BITRATE_MASK                  57
#define NL80211_CMD_SET_WIPHY                            2
#define NL80211_CMD_SET_WOWLAN                           74
#define NL80211_CMD_START_AP                             15
#define NL80211_CMD_STOP_AP                              16
#define NL80211_CMD_TRIGGER_SCAN                         33
#define NL80211_CMD_UNEXPECTED_FRAME                     83
#define NL80211_CMD_UPDATE_CONNECT_PARAMS                122
#define NL80211_CMD_UPDATE_OWE_INFO                      135

#define NL80211_CQM_RSSI_THRESHOLD_EVENT_LOW             0

#define NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK       15
#define NL80211_EXT_FEATURE_BEACON_PROTECTION_CLIENT     46
#define NL80211_EXT_FEATURE_BSS_PARENT_TSF               4
#define NL80211_EXT_FEATURE_CAN_REPLACE_PTK0             31
#define NL80211_EXT_FEATURE_CONTROL_PORT_NO_PREAUTH      42
#define NL80211_EXT_FEATURE_CONTROL_PORT_OVER_NL80211    26
#define NL80211_EXT_FEATURE_CONTROL_PORT_OVER_NL80211_TX_STATUS 48
#define NL80211_EXT_FEATURE_EXT_KEY_ID                   36
#define NL80211_EXT_FEATURE_RRM                          1
#define NL80211_EXT_FEATURE_SAE_OFFLOAD                  38
#define NL80211_EXT_FEATURE_SCAN_START_TIME              3

#define NL80211_FEATURE_ACTIVE_MONITOR                   131072
#define NL80211_FEATURE_AP_SCAN                          256
#define NL80211_FEATURE_FULL_AP_CLIENT_STATE             32768
#define NL80211_FEATURE_HT_IBSS                          2
#define NL80211_FEATURE_INACTIVITY_TIMER                 4
#define NL80211_FEATURE_LOW_PRIORITY_SCAN                64
#define NL80211_FEATURE_SAE                              32
#define NL80211_FEATURE_SCAN_FLUSH                       128
#define NL80211_FEATURE_SCAN_RANDOM_MAC_ADDR             536870912
#define NL80211_FEATURE_SK_TX_STATUS                     1
#define NL80211_FEATURE_USERSPACE_MPM                    65536

#define NL80211_FREQUENCY_ATTR_DISABLED                  2
#define NL80211_FREQUENCY_ATTR_FREQ                      1
#define NL80211_FREQUENCY_ATTR_MAX_TX_POWER              6
#define NL80211_FREQUENCY_ATTR_NO_IR                     3
#define NL80211_FREQUENCY_ATTR_RADAR                     5

#define NL80211_IFACE_COMB_LIMITS                        1
#define NL80211_IFACE_COMB_MAXNUM                        2
#define NL80211_IFACE_COMB_NUM_CHANNELS                  4
#define NL80211_IFACE_LIMIT_MAX                          1
#define NL80211_IFACE_LIMIT_TYPES                        2

#define NL80211_IFTYPE_ADHOC                             1
#define NL80211_IFTYPE_AP                                3
#define NL80211_IFTYPE_AP_VLAN                           4
#define NL80211_IFTYPE_MESH_POINT                        7
#define NL80211_IFTYPE_MONITOR                           6
#define NL80211_IFTYPE_P2P_CLIENT                        8
#define NL80211_IFTYPE_P2P_DEVICE                        10
#define NL80211_IFTYPE_P2P_GO                            9
#define NL80211_IFTYPE_STATION                           2
#define NL80211_IFTYPE_UNSPECIFIED                       0
#define NL80211_IFTYPE_WDS                               5

#define NL80211_KEYTYPE_GROUP                            0
#define NL80211_KEYTYPE_PAIRWISE                         1

#define NL80211_KEY_CIPHER                               3
#define NL80211_KEY_DATA                                 1
#define NL80211_KEY_DEFAULT                              5
#define NL80211_KEY_DEFAULT_MGMT                         6
#define NL80211_KEY_DEFAULT_TYPES                        8
#define NL80211_KEY_IDX                                  2
#define NL80211_KEY_SEQ                                  4
#define NL80211_KEY_TYPE                                 7

#define NL80211_MFP_NO                                   0
#define NL80211_MFP_OPTIONAL                             2
#define NL80211_MFP_REQUIRED                             1

#define NL80211_PROTOCOL_FEATURE_SPLIT_WIPHY_DUMP        1

#define NL80211_PS_DISABLED                              0
#define NL80211_PS_ENABLED                               1

#define NL80211_RATE_INFO_BITRATE                        1
#define NL80211_RATE_INFO_BITRATE32                      5

#define NL80211_REGDOM_TYPE_COUNTRY                      0
#define NL80211_REGDOM_TYPE_WORLD                        1

#define NL80211_SCAN_FLAG_FLUSH                          2
#define NL80211_SCAN_FLAG_RANDOM_ADDR                    8

#define NL80211_STA_FLAG_ASSOCIATED                      7
#define NL80211_STA_FLAG_AUTHENTICATED                   5
#define NL80211_STA_FLAG_AUTHORIZED                      1
#define NL80211_STA_FLAG_MFP                             4
#define NL80211_STA_FLAG_WME                             3
#define NL80211_STA_INFO_CONNECTED_TIME                  16
#define NL80211_STA_INFO_INACTIVE_TIME                   1
#define NL80211_STA_INFO_RX_BITRATE                      14
#define NL80211_STA_INFO_RX_BYTES                        2
#define NL80211_STA_INFO_RX_PACKETS                      9
#define NL80211_STA_INFO_SIGNAL                          7
#define NL80211_STA_INFO_SIGNAL_AVG                      13
#define NL80211_STA_INFO_STA_FLAGS                       17
#define NL80211_STA_INFO_TX_BITRATE                      8
#define NL80211_STA_INFO_TX_BYTES                        3
#define NL80211_STA_INFO_TX_PACKETS                      10

#define NL80211_RRF_DFS                                  16
#define NL80211_RRF_NO_IR                                128

/* IEEE 802.11 cipher and AKM suite selectors (OUI 00-0F-AC, 802.11-2020 9.4.2.24) */
#define WLAN_CIPHER_SUITE_WEP40    0x000fac01u
#define WLAN_CIPHER_SUITE_TKIP     0x000fac02u
#define WLAN_CIPHER_SUITE_CCMP     0x000fac04u
#define WLAN_CIPHER_SUITE_WEP104   0x000fac05u
#define WLAN_CIPHER_SUITE_AES_CMAC 0x000fac06u
#define WLAN_CIPHER_SUITE_GCMP     0x000fac08u
#define WLAN_AKM_SUITE_8021X       0x000fac01u
#define WLAN_AKM_SUITE_PSK         0x000fac02u
#define WLAN_AKM_SUITE_PSK_SHA256  0x000fac06u
#define WLAN_AKM_SUITE_SAE         0x000fac08u

/* generic netlink controller (linux/genetlink.h) */
#define GENL_ID_CTRL               0x10
#define CTRL_CMD_NEWFAMILY         1
#define CTRL_CMD_GETFAMILY         3
#define CTRL_ATTR_FAMILY_ID        1
#define CTRL_ATTR_FAMILY_NAME      2
#define CTRL_ATTR_VERSION          3
#define CTRL_ATTR_HDRSIZE          4
#define CTRL_ATTR_MAXATTR          5
#define CTRL_ATTR_OPS              6
#define CTRL_ATTR_MCAST_GROUPS     7
#define CTRL_ATTR_OP_ID            1
#define CTRL_ATTR_OP_FLAGS         2
#define CTRL_ATTR_MCAST_GRP_NAME   1
#define CTRL_ATTR_MCAST_GRP_ID     2
#define GENL_ADMIN_PERM            0x01
#define GENL_UNS_ADMIN_PERM        0x10
#define GENL_CMD_CAP_DO            0x02
#define GENL_CMD_CAP_DUMP          0x04


/* joining, keys, peers */
#define NL80211_ATTR_STA_LISTEN_INTERVAL                 18
#define NL80211_ATTR_STA_AID                             16
#define NL80211_ATTR_STA_WME                             129
#define NL80211_ATTR_STA_CAPABILITY                      171
#define NL80211_ATTR_RX_SIGNAL_DBM                       151
#define NL80211_ATTR_LOCAL_STATE_CHANGE                  95
#define NL80211_ATTR_DONT_WAIT_FOR_ACK                   142
#define NL80211_ATTR_KEY_DEFAULT_TYPES                   110
#define NL80211_ATTR_PID                                 82
#define NL80211_ATTR_NETNS_FD                            219
#define NL80211_CMD_SET_BEACON                           14
#define NL80211_CMD_SET_WIPHY_NETNS                      49
#define NL80211_KEY_DEFAULT_TYPE_UNICAST                 1
#define NL80211_KEY_DEFAULT_TYPE_MULTICAST               2
#define NL80211_STA_INFO_RX_BYTES64                      23
#define NL80211_STA_INFO_TX_BYTES64                      24
#define NL80211_STA_INFO_TX_FAILED                       12
#define NL80211_STA_INFO_RX_DROP_MISC                    28
#define NL80211_STA_INFO_BSS_PARAM                       15
#define NL80211_STA_BSS_PARAM_DTIM_PERIOD                4
#define NL80211_STA_BSS_PARAM_BEACON_INTERVAL            5

#endif
