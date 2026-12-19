#pragma once

// Non-secret tunables. Credentials and the WOL target live in secrets.h
// (copy secrets.h.example to secrets.h and fill it in).

#define TELEGRAM_POLL_INTERVAL_MS 1000UL
#define WOL_UDP_PORT 9
#define STATUS_CHECK_TIMEOUT_MS 1500

// W5500 Ethernet module, cabled directly to the PC's wired NIC. Carries
// everything to/from the PC -- WOL, /status, /shutdown -- while WiFi is used
// only for Telegram and NTP (see setupEthernet() in main.cpp). SPI pins
// are routed through the S3's GPIO matrix, so any free GPIOs work -- avoid
// 26-32 (flash), 33-37 (octal PSRAM), 19/20 (USB), 0/3/45/46 (strapping).
#define ETH_SPI_MISO 4
#define ETH_SPI_MOSI 5
#define ETH_SPI_CS 6
#define ETH_SPI_SCK 7
#define ETH_RST_PIN 15                       // -1 if RST isn't wired
// No DHCP server on a point-to-point cable, so both ends get static
// addresses on a private subnet: the W5500 here, and the PC's wired NIC
// (TARGET.ip in secrets.h, e.g. 192.168.250.2 -- must be inside this
// subnet). WOL goes to the limited broadcast address (an Ethernet broadcast
// frame), so it works while the PC is off and has no IP.
#define ETH_MAC {0x02, 0xE5, 0x50, 0x00, 0x00, 0x01}  // locally administered
#define ETH_LOCAL_IP 192, 168, 250, 1
#define ETH_SUBNET 255, 255, 255, 0
#define ETH_WOL_BROADCAST_IP 255, 255, 255, 255
#define ETH_LINK_WAIT_MS 4000UL   // after (re)init: wait for PHY auto-negotiation

// Connection self-healing (see loop() / checkTelegramHealth() in main.cpp).
#define WIFI_CONNECT_TIMEOUT_MS 20000UL      // per WiFi.begin() attempt
#define WIFI_CONNECT_ATTEMPTS 3              // then ESP.restart()
#define TELEGRAM_HEALTH_CHECK_MS 300000UL    // getMe() probe while healthy (5 min)
#define TELEGRAM_RETRY_CHECK_MS 30000UL      // ...and while failing (30 s)
#define TELEGRAM_MAX_FAIL_MS 900000UL        // no Telegram success this long => reboot (15 min)
#define TELEGRAM_TLS_HANDSHAKE_TIMEOUT_S 20  // library default is 120 s, > the watchdog
#define TELEGRAM_MAX_MESSAGE_LEN 8192        // library default 1500 truncates big updates
#define LOOP_WATCHDOG_TIMEOUT_S 60           // task watchdog: reboot if loop() stalls

// pc-remote-wakeup-agent (see agent/linux/) — used for /status when the target
// has agentPort set, and for /shutdown.
#define AGENT_QUERY_TIMEOUT_MS 6000        // TCP connect+response timeout; must
                                           // exceed agent.py's 3 s `who` call and
                                           // a slow `sudo shutdown` reply
#define AGENT_MAX_RESPONSE_LEN 1024        // cap single-line agent response
#define SHUTDOWN_CONFIRM_TIMEOUT_MS 30000UL // how long "/shutdown" stays
                                             // pending before it needs re-asking
#define UNAUTH_REPLY_COOLDOWN_MS 10000UL   // min interval between "not authorized"
                                             // replies to prevent spam/429 DoS

// Status LEDs (optional). Many ESP32-S3 dev boards expose a plain GPIO
// LED or an addressable RGB LED on a different pin, so this is off by
// default — uncomment and set the right pins for your board/wiring if
// you want visual indicators.
//   STATUS_LED_PIN   (green) lights once WiFi + the bot finish setup.
//   ACTIVITY_LED_PIN (red)   flashes briefly whenever a /wake command
//                            actually sends a WOL magic packet.
// #define ENABLE_STATUS_LED
#define STATUS_LED_PIN 2
#define ACTIVITY_LED_PIN 1
#define ACTIVITY_LED_FLASH_MS 150
