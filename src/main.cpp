// ESP32-S3-N16R8 Wake-on-LAN Telegram bot.
//
// Listens for Telegram messages (over WiFi) and, from authorized chats,
// wakes / checks / shuts down the PC over a W5500 Ethernet module cabled
// straight to the PC's wired NIC.
//
// Setup: see README.md. You need include/secrets.h (copy from
// secrets.h.example) with your WiFi, bot token, chat whitelist and target.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <SPI.h>
#include <Ethernet.h>
#include <UniversalTelegramBot.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <mbedtls/md.h>
#include <time.h>

#include "config.h"
#include "secrets.h"
#include "telegram_ca_cert.h"

WiFiClientSecure securedClient;
UniversalTelegramBot bot(BOT_TOKEN, securedClient);
EthernetUDP ethUdp;
bool ethReady = false; // W5500 found and initialized -- see setupEthernet()
bool ensureEthernet();  // defined after setupEthernet(); call before PC actions
const char *const ERR_LINK_DOWN = "Ethernet link down";

unsigned long lastPollTime = 0;

// Connection self-healing state -- see checkTelegramHealth() and loop().
unsigned long lastTelegramOk = 0;   // last time any Telegram request succeeded
unsigned long lastHealthCheck = 0;
bool telegramHealthy = true;
unsigned long wifiLostAt = 0;       // 0 = WiFi currently up
unsigned long lastUnauthReplyAt = 0; // cooldown for "Not authorized" replies
bool hasUnauthReply = false;

// ---------------------------------------------------------------------------

bool isAuthorized(int64_t chatId) {
  for (int64_t id : ALLOWED_CHAT_IDS) {
    if (id == chatId) return true;
  }
  return false;
}

void parseMac(const char *str, uint8_t *mac) {
  int v[6] = {0};
  sscanf(str, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
  for (int i = 0; i < 6; i++) mac[i] = (uint8_t)v[i];
}

// Sends the magic packet out the W5500 (not WiFi). Returns nullptr on
// success, or a short reason it couldn't be sent.
const char *sendMagicPacket(const WolTarget &target) {
  if (!ensureEthernet()) return "no W5500 Ethernet module detected";
  // A powered-off PC with WOL armed keeps its NIC up (usually at 10 Mbps),
  // so link-down means cable, BIOS WOL / ErP setting, or no standby power.
  if (Ethernet.linkStatus() == LinkOFF) return ERR_LINK_DOWN;

  uint8_t mac[6];
  parseMac(target.mac, mac);

  uint8_t packet[102];
  memset(packet, 0xFF, 6);
  for (int i = 1; i <= 16; i++) {
    memcpy(&packet[i * 6], mac, 6);
  }

  if (!ethUdp.beginPacket(IPAddress(ETH_WOL_BROADCAST_IP), WOL_UDP_PORT)) {
    return "Ethernet send failed";
  }
  ethUdp.write(packet, sizeof(packet));
  if (!ethUdp.endPacket()) return "Ethernet send failed";
  return nullptr;
}

// target.ip is the PC's static address on the W5500 link (see config.h),
// so this and the agent client go over the cable, not WiFi.
IPAddress targetIp(const WolTarget &target) {
  IPAddress ip;
  ip.fromString(target.ip);
  return ip;
}

bool checkOnline(const WolTarget &target) {
  if (!ethReady) return false;
  EthernetClient client;
  client.setConnectionTimeout(STATUS_CHECK_TIMEOUT_MS);
  bool ok = client.connect(targetIp(target), target.statusPort);
  client.stop();
  return ok;
}

#ifdef ENABLE_STATUS_LED
void flashActivityLed() {
  digitalWrite(ACTIVITY_LED_PIN, HIGH);
  delay(ACTIVITY_LED_FLASH_MS);
  digitalWrite(ACTIVITY_LED_PIN, LOW);
}
#endif

// --- Inline keyboards ------------------------------------------------------
//
// Buttons carry short callback_data strings (Telegram caps them at 64
// bytes):
//   "w" / "s" / "d" wake / status / shutdown the PC
//   "c"             confirm a pending shutdown
//   "x"             cancel a pending shutdown
// Handled by handleCallback().

void addButton(JsonArray row, const String &text, const String &data) {
  JsonObject b = row.add<JsonObject>();
  b["text"] = text;
  b["callback_data"] = data;
}

String keyboardJson(JsonDocument &doc) {
  String out;
  serializeJson(doc, out);
  return out;
}

// Attached to the /start and /help reply. Shutdown only appears when the
// PC has a pc-remote-wakeup-agent to send it to.
String actionKeyboard() {
  JsonDocument doc;
  JsonArray row = doc.to<JsonArray>().add<JsonArray>();
  addButton(row, "\xE2\x9A\xA1 Wake", "w");
  addButton(row, "\xF0\x9F\x93\x8A Status", "s");
  if (TARGET.agentPort != 0) {
    addButton(row, "\xF0\x9F\x9B\x91 Shutdown", "d");
  }
  return keyboardJson(doc);
}

String shutdownConfirmKeyboard() {
  JsonDocument doc;
  JsonArray row = doc.to<JsonArray>().add<JsonArray>();
  addButton(row, "\xE2\x9C\x85 Confirm shutdown", "c");
  addButton(row, "\xE2\x9C\x96 Cancel", "x");
  return keyboardJson(doc);
}

// --- pc-remote-wakeup-agent client (see agent/linux/) --------------------
//
// /status (on a target with agentPort set) and /shutdown both talk to a
// small companion agent running on that PC over a single authenticated TCP
// line: "<CMD>|<unix_ts>|<nonce>|<hex_hmac>\n", where hex_hmac is
// HMAC-SHA256(AGENT_SHARED_SECRET, "<CMD>|<unix_ts>|<nonce>"). The agent
// rejects anything whose timestamp is far from its own clock, so this
// requires the ESP32's clock to be NTP-synced — see syncTime().

const char *const MSG_NO_W5500 = ": no W5500 Ethernet module detected";
const char *const MSG_CLOCK_NOT_SYNCED =
    "\xE2\x8F\xB0 The bot's clock isn't synced yet (NTP over WiFi), so the "
    "agent would reject the request. Try again in a minute.";

// Before NTP succeeds the clock counts up from 1970 and the agent rejects
// every request as stale, which would otherwise look like "PC unreachable".
// Compare against a recent date, not "near zero": without NTP the clock
// would pass a small threshold after a day or so of uptime.
bool clockSynced() { return time(nullptr) >= 1700000000; } // Nov 2023

String hmacSha256Hex(const char *key, const String &msg) {
  uint8_t result[32];
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  mbedtls_md_setup(&ctx, info, 1 /* HMAC */);
  mbedtls_md_hmac_starts(&ctx, (const uint8_t *)key, strlen(key));
  mbedtls_md_hmac_update(&ctx, (const uint8_t *)msg.c_str(), msg.length());
  mbedtls_md_hmac_finish(&ctx, result);
  mbedtls_md_free(&ctx);

  static const char *hexDigits = "0123456789abcdef";
  String hex;
  hex.reserve(64);
  for (uint8_t b : result) {
    hex += hexDigits[b >> 4];
    hex += hexDigits[b & 0x0F];
  }
  return hex;
}

// Sends a signed "<cmd>|ts|nonce|hmac" line to target.ip:target.agentPort and
// returns the agent's first response line (no trailing newline), or "" on
// any failure: connect refused, timeout, or no reply (which is also what an
// auth failure looks like on the agent side — see agent/linux/agent.py).
String sendAgentCommand(const WolTarget &target, const char *cmd) {
  time_t ts = time(nullptr);
  char nonceHex[33];
  snprintf(nonceHex, sizeof(nonceHex), "%08x%08x%08x%08x",
           (unsigned)esp_random(), (unsigned)esp_random(),
           (unsigned)esp_random(), (unsigned)esp_random());

  String signedPart =
      String(cmd) + "|" + String((unsigned long)ts) + "|" + nonceHex;
  String line = signedPart + "|" + hmacSha256Hex(AGENT_SHARED_SECRET, signedPart) + "\n";

  if (!ethReady) return "";
  EthernetClient client;
  client.setConnectionTimeout(AGENT_QUERY_TIMEOUT_MS);
  client.setTimeout(1000);
  if (!client.connect(targetIp(target), target.agentPort)) return "";
  client.print(line);

  String response;
  bool gotNewline = false;
  unsigned long start = millis();
  while (millis() - start < (unsigned long)AGENT_QUERY_TIMEOUT_MS) {
    while (client.available()) {
      int ch = client.read();
      if (ch < 0) break;
      if (ch == '\n') {
        gotNewline = true;
        break;
      }
      if (ch != '\r') {
        if (response.length() >= AGENT_MAX_RESPONSE_LEN) {
          response = "";
          gotNewline = true;
          break;
        }
        response += (char)ch;
      }
    }
    if (gotNewline) break;
    // The agent closes without replying on an auth failure; don't wait out
    // the full timeout for a reply that can't come.
    if (!client.connected()) break;
    esp_task_wdt_reset();
    delay(10);
  }
  // stop() waits up to the connection timeout for a clean close, which a PC
  // that's going down may never finish; don't let that add another 6 s.
  client.setConnectionTimeout(500);
  client.stop();
  esp_task_wdt_reset();
  return response;
}

// The agent's reply: "OK", "FAIL" (reached, but `sudo shutdown` failed --
// see the sudoers grant in agent/linux/README.md), "PENDING" (still running
// when the agent had to reply), or "" if unreachable.
String sendShutdownCommand(const WolTarget &target) {
  return sendAgentCommand(target, "SHUTDOWN");
}

bool queryHealth(const WolTarget &target, JsonDocument &doc) {
  String response = sendAgentCommand(target, "STATUS");
  if (response.length() == 0) return false;
  return deserializeJson(doc, response) == DeserializationError::Ok;
}

String formatHealthMessage(const WolTarget &target, JsonDocument &doc) {
  String msg = "\xE2\x9C\x85 " + String(target.name) + " is online\n";

  if (!doc["uptime_s"].isNull()) {
    long upSec = doc["uptime_s"].as<long>();
    msg += "  uptime: " + String(upSec / 86400) + "d " +
           String((upSec % 86400) / 3600) + "h\n";
  }

  String line2;
  if (!doc["load1"].isNull()) {
    line2 += "load: " + String(doc["load1"].as<float>(), 2);
  }
  if (!doc["mem_pct"].isNull()) {
    if (line2.length()) line2 += " \xC2\xB7 ";
    line2 += "mem: " + String(doc["mem_pct"].as<float>(), 0) + "%";
  }
  if (!doc["disk_pct"].isNull()) {
    if (line2.length()) line2 += " \xC2\xB7 ";
    line2 += "disk: " + String(doc["disk_pct"].as<float>(), 0) + "%";
  }
  if (!doc["temp_c"].isNull()) {
    if (line2.length()) line2 += " \xC2\xB7 ";
    line2 += "temp: " + String(doc["temp_c"].as<float>(), 1) + "\xC2\xB0" + "C";
  }
  if (line2.length()) msg += "  " + line2;

  // Presence: who's logged in and how recently active (tty-activity based,
  // not just "a session exists" -- see read_session_activity() in
  // agent.py). Absent entirely on an older agent build, so this degrades
  // gracefully like every other field here.
  if (doc["users"].is<JsonArray>()) {
    JsonArray users = doc["users"].as<JsonArray>();
    String line3;
    if (users.size() == 0) {
      line3 = "\xF0\x9F\x91\xA4 no one logged in";
    } else {
      String names;
      for (JsonVariant u : users) {
        if (names.length()) names += ", ";
        names += u.as<const char *>();
      }
      line3 = "\xF0\x9F\x91\xA4 " + names;
      if (!doc["idle_min"].isNull()) {
        float idleMin = doc["idle_min"].as<float>();
        line3 += idleMin < 1.0 ? " (active now)"
                                : " (idle " + String(idleMin, 1) + "m)";
      }
    }
    msg += "\n  " + line3;
  }

  return msg;
}

// --- /shutdown confirmation state ------------------------------------------
//
// "/shutdown" arms a pending confirmation per chat; only a follow-up
// "/shutdown_confirm" within SHUTDOWN_CONFIRM_TIMEOUT_MS actually sends the
// command. Any other command from that chat clears it, so a stray late
// "/shutdown_confirm" can't fire against an unrelated request.
//
// Underscore, not hyphen: Telegram's BotCommand.command must match
// ^[a-z0-9_]{1,32}$ (no hyphens), and a bare hyphen is also at the mercy of
// mobile keyboards' "smart punctuation" silently swapping it for a
// different Unicode dash character, which would break an exact string
// match here without it ever looking wrong on screen. Underscore sidesteps
// both problems and can be registered in the "/" menu below.

struct PendingShutdown {
  int64_t chatId = 0;
  bool armed = false;
  unsigned long expiresAt = 0;
};

PendingShutdown pendingShutdowns[8]; // generous headroom vs. ALLOWED_CHAT_IDS

PendingShutdown *findPendingShutdown(int64_t chatId) {
  for (auto &p : pendingShutdowns) {
    if (p.armed && p.chatId == chatId) return &p;
  }
  return nullptr;
}

void clearPendingShutdown(int64_t chatId) {
  for (auto &p : pendingShutdowns) {
    if (p.chatId == chatId) p = PendingShutdown{};
  }
}

void setPendingShutdown(int64_t chatId) {
  clearPendingShutdown(chatId);
  unsigned long now = millis();
  for (auto &p : pendingShutdowns) {
    if (!p.armed || (long)(now - p.expiresAt) > 0) {
      p.chatId = chatId;
      p.armed = true;
      p.expiresAt = now + SHUTDOWN_CONFIRM_TIMEOUT_MS;
      return;
    }
  }
  // No free slot -- shouldn't happen with 8 slots vs. a handful of allowed
  // chats; worst case this request's confirm step silently can't be armed.
}

void handleShutdownRequest(const String &chatId, int64_t chatIdNum) {
  const WolTarget &t = TARGET;
  if (t.agentPort == 0) {
    bot.sendMessage(chatId, "\xE2\x9A\xA0\xEF\xB8\x8F " + String(t.name) +
                                 " has no shutdown agent configured.", "");
    return;
  }
  if (!ensureEthernet()) {
    bot.sendMessage(chatId, "\xE2\x9D\x8C Can't shut down " + String(t.name) +
                                 MSG_NO_W5500, "");
    return;
  }
  if (!clockSynced()) {
    bot.sendMessage(chatId, MSG_CLOCK_NOT_SYNCED, "");
    return;
  }

  // Show current status (including who's logged in / idle time) right in
  // the confirmation prompt, so shutting down a machine someone's actively
  // using is a visible choice, not a surprise. Best-effort: if the query
  // fails, still let the confirm flow proceed -- a flaky STATUS read
  // doesn't necessarily mean SHUTDOWN will fail too.
  String msg;
  JsonDocument doc;
  if (queryHealth(t, doc)) {
    msg = formatHealthMessage(t, doc) + "\n\n";
  }

  setPendingShutdown(chatIdNum);
  msg += "\xE2\x9A\xA0\xEF\xB8\x8F This will shut down " + String(t.name) +
         " now.\nTap Confirm (or send /shutdown_confirm) within 30s to proceed.";
  bot.sendMessageWithInlineKeyboard(chatId, msg, "", shutdownConfirmKeyboard());
}

void handleShutdownConfirm(const String &chatId, int64_t chatIdNum) {
  PendingShutdown *p = findPendingShutdown(chatIdNum);
  // Signed difference rather than millis() > expiresAt, so this stays
  // correct across the ~49.7-day millis() wraparound.
  if (!p || (long)(millis() - p->expiresAt) > 0) {
    clearPendingShutdown(chatIdNum);
    bot.sendMessage(chatId, "No pending shutdown to confirm.", "");
    return;
  }

  clearPendingShutdown(chatIdNum);
  const String name(TARGET.name);
  if (!ensureEthernet()) {
    bot.sendMessage(chatId, "\xE2\x9D\x8C Can't shut down " + name + MSG_NO_W5500, "");
    return;
  }
  if (!clockSynced()) {
    bot.sendMessage(chatId, MSG_CLOCK_NOT_SYNCED, "");
    return;
  }
  String reply = sendShutdownCommand(TARGET);
  if (reply == "OK") {
    bot.sendMessage(chatId, "\xF0\x9F\x9B\x91 Shutdown sent to " + name, "");
  } else if (reply == "PENDING") {
    bot.sendMessage(chatId, "\xE2\x8F\xB3 Shutdown started on " + name + " but hadn't "
                            "finished when the agent replied -- check /status in a minute.", "");
  } else if (reply.length() == 0) {
    // Also what a successful shutdown looks like if systemd stops the agent
    // before its reply gets out.
    bot.sendMessage(chatId, "\xE2\x9D\x93 No reply from " + name + "'s agent -- it may be "
                            "unreachable, or already shutting down. Check /status in a minute.", "");
  } else {
    bot.sendMessage(chatId, "\xE2\x9D\x8C " + name + "'s agent was reached but the shutdown "
                            "command failed (reply: " + reply + "). Check the agent's "
                            "sudoers grant -- see agent/linux/README.md.", "");
  }
}

// ---------------------------------------------------------------------------

void doWake(const String &chatId) {
  const WolTarget &t = TARGET;
  const char *err = sendMagicPacket(t);
  if (err) {
    String msg = "\xE2\x9D\x8C Couldn't wake " + String(t.name) + ": " + err;
    if (err == ERR_LINK_DOWN) {
      msg += "\nCheck the cable, and that the PC's NIC keeps standby power "
             "(WOL enabled in BIOS, ErP / deep sleep off).";
    }
    bot.sendMessage(chatId, msg, "");
    return;
  }
#ifdef ENABLE_STATUS_LED
  flashActivityLed();
#endif
  bot.sendMessage(chatId, "\xF0\x9F\x93\xA1 Magic packet sent to " + String(t.name) +
                               " (" + t.mac + ") via Ethernet", "");
}

void doStatus(const String &chatId) {
  const WolTarget &t = TARGET;
  if (!ensureEthernet()) {
    bot.sendMessage(chatId, "\xE2\x9D\x8C Can't check " + String(t.name) +
                                 MSG_NO_W5500, "");
    return;
  }
  if (t.agentPort != 0) {
    if (!clockSynced()) {
      bot.sendMessage(chatId, MSG_CLOCK_NOT_SYNCED, "");
      return;
    }
    JsonDocument doc;
    if (queryHealth(t, doc)) {
      bot.sendMessage(chatId, formatHealthMessage(t, doc), "");
    } else {
      bot.sendMessage(chatId, "\xF0\x9F\x92\xA4 " + String(t.name) +
                                   " looks offline/unreachable (agent port " +
                                   String(t.agentPort) + ")", "");
    }
  } else {
    bool online = checkOnline(t);
    bot.sendMessage(chatId,
        (online ? "\xE2\x9C\x85 " : "\xF0\x9F\x92\xA4 ") + String(t.name) +
            (online ? " looks online (port " : " looks offline/unreachable (port ") +
            String(t.statusPort) + ")",
        "");
  }
}

void handleCommand(const String &chatId, const String &fromName, String text) {
  text.trim();

  // Commands take no arguments (there's only one PC); anything after the
  // first space is ignored.
  int spaceIdx = text.indexOf(' ');
  String command = spaceIdx == -1 ? text : text.substring(0, spaceIdx);

  // Strip "@BotName" that Telegram appends to commands in group chats.
  int atIdx = command.indexOf('@');
  if (atIdx != -1) command = command.substring(0, atIdx);

  // Telegram chat IDs can exceed 32 bits; parse as 64-bit explicitly.
  int64_t chatIdNum = strtoll(chatId.c_str(), nullptr, 10);

  // Any command other than /shutdown or /shutdown_confirm cancels a pending
  // confirmation, so a stray late /shutdown_confirm can't fire against an
  // old request.
  if (command != "/shutdown" && command != "/shutdown_confirm") {
    clearPendingShutdown(chatIdNum);
  }

  if (command == "/start" || command == "/help") {
    bot.sendMessageWithInlineKeyboard(chatId,
        "Wake-on-LAN bot for " + String(TARGET.name) + "\n\n"
        "/wake - send a magic packet\n"
        "/status - check if the PC is online\n"
        "/shutdown - ask to shut the PC down\n"
        "/shutdown_confirm - confirm within 30s to proceed\n"
        "/whoami - show your chat ID",
        "", actionKeyboard());
  } else if (command == "/whoami") {
    bot.sendMessage(chatId, "Chat ID: " + chatId + "\nName: " + fromName, "");
  } else if (command == "/wake") {
    doWake(chatId);
  } else if (command == "/status") {
    doStatus(chatId);
  } else if (command == "/shutdown") {
    handleShutdownRequest(chatId, chatIdNum);
  } else if (command == "/shutdown_confirm") {
    handleShutdownConfirm(chatId, chatIdNum);
  } else {
    bot.sendMessage(chatId, "Unknown command. Try /help", "");
  }
}

// Inline-button taps -- see the callback_data format above addButton().
// Actions reply with a new message, same as the typed commands.
void handleCallback(const String &chatId, int64_t chatIdNum, const String &data,
                    int messageId) {
  if (data == "w") {
    clearPendingShutdown(chatIdNum);
    doWake(chatId);
  } else if (data == "s") {
    clearPendingShutdown(chatIdNum);
    doStatus(chatId);
  } else if (data == "d") {
    handleShutdownRequest(chatId, chatIdNum);
  } else if (data == "c") {
    handleShutdownConfirm(chatId, chatIdNum);
  } else if (data == "x") {
    clearPendingShutdown(chatIdNum);
    bot.sendMessage(chatId, "Shutdown cancelled.", "", messageId);
  } else {
    // e.g. a button from an older firmware's message still in chat history.
    bot.sendMessage(chatId, "That button is outdated -- send /help for current ones.", "");
  }
}

void handleNewMessages(int numNewMessages) {
  for (int i = 0; i < numNewMessages; i++) {
    // Each update may do several TLS round trips plus an agent call; give
    // each one the full watchdog window.
    esp_task_wdt_reset();
    String type = bot.messages[i].type;
    if (type != "message" && type != "callback_query") continue;

    String chatId = bot.messages[i].chat_id;
    String fromId = bot.messages[i].from_id;
    String text = bot.messages[i].text;
    String fromName = bot.messages[i].from_name;

    // Telegram chat/user IDs can exceed 32 bits; parse as 64-bit explicitly.
    int64_t chatIdNum = strtoll(chatId.c_str(), nullptr, 10);
    int64_t fromIdNum = strtoll(fromId.c_str(), nullptr, 10);

    // Restrict control to direct 1:1 private chats (chat_id == from_id > 0)
    // so group chats/channels can never trigger commands or shutdowns.
    bool privateAuthorized =
        chatIdNum > 0 && chatIdNum == fromIdNum && isAuthorized(fromIdNum);

    if (type == "callback_query") {
      // Always answer, even if unauthorized, or the button spins forever.
      bot.answerCallbackQuery(bot.messages[i].query_id);
      if (privateAuthorized) {
        handleCallback(chatId, chatIdNum, text, bot.messages[i].message_id);
      }
      continue;
    }

    if (!privateAuthorized) {
      // Only reply in private DMs, and rate-limit replies so unknown senders
      // cannot trigger outbound Telegram API floods / 429 rate limits.
      unsigned long now = millis();
      if (chatIdNum > 0 &&
          (!hasUnauthReply || now - lastUnauthReplyAt >= UNAUTH_REPLY_COOLDOWN_MS)) {
        lastUnauthReplyAt = now;
        hasUnauthReply = true;
        bot.sendMessage(chatId,
            "\xE2\x9B\x94 Not authorized.\nYour chat ID is " + chatId +
                " — ask the device owner to add it.",
            "");
      }
      continue;
    }

    handleCommand(chatId, fromName, text);
  }
}

// ---------------------------------------------------------------------------

// Bounded: a few fresh begin() attempts, then reboot -- an unbounded wait
// here used to be able to hang the board until someone pressed reset.
void connectWiFi() {
  for (int attempt = 1; attempt <= WIFI_CONNECT_ATTEMPTS; attempt++) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false); // modem sleep makes long-lived links flakier
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.printf("Connecting to WiFi (attempt %d)", attempt);
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED &&
           millis() - start < WIFI_CONNECT_TIMEOUT_MS) {
      esp_task_wdt_reset();
      delay(500);
      Serial.print(".");
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) {
      Serial.print("Connected, IP: ");
      Serial.println(WiFi.localIP());
      return;
    }
  }
  Serial.println("WiFi connect failed, restarting.");
  ESP.restart();
}

// getUpdates() returns 0 both for "no new messages" and "request failed",
// and the library only reconnects when its TLS client reports
// !connected() -- which a silently dropped (half-open) connection doesn't.
// So probe with getMe() periodically: on failure drop the TLS socket so the
// next request does a fresh handshake, and if Telegram stays unreachable
// for TELEGRAM_MAX_FAIL_MS, reboot as a last resort.
void checkTelegramHealth() {
  unsigned long interval =
      telegramHealthy ? TELEGRAM_HEALTH_CHECK_MS : TELEGRAM_RETRY_CHECK_MS;
  if (millis() - lastHealthCheck < interval) return;
  lastHealthCheck = millis();

  bool ok = bot.getMe();
  if (!ok) {
    Serial.println("Telegram probe failed; resetting TLS connection.");
    securedClient.stop();
    ok = bot.getMe();
  }
  if (ok) {
    lastTelegramOk = millis();
    telegramHealthy = true;
    return;
  }
  telegramHealthy = false;
  if (millis() - lastTelegramOk > TELEGRAM_MAX_FAIL_MS) {
    Serial.println("Telegram unreachable too long, restarting.");
    ESP.restart();
  }
}

// The pc-remote-wakeup-agent protocol authenticates requests by timestamp, so the
// ESP32's clock needs to be roughly right (agent.py's CLOCK_SKEW_S is 30s).
// Bounded retry loop -- if NTP is unreachable, /wake and legacy /status still
// work fine; only agent-backed /status and /shutdown would fail (rejected as
// stale by the agent; doStatus()/shutdown check clockSynced() and say so).
void syncTime() {
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  Serial.print("Syncing time");
  int retries = 0;
  while (!clockSynced() && retries < 20) {
    delay(500);
    Serial.print(".");
    retries++;
  }
  Serial.println();
  Serial.println(clockSynced() ? "Time synced."
                               : "Time sync failed (retrying in background; agent commands wait).");
}

// W5500 on its own SPI pins, cabled straight to the PC: carries the WOL
// magic packet, the TCP-probe /status and the agent's /status / /shutdown.
// The WIZnet Ethernet library runs the W5500's hardware TCP/IP stack and
// never registers an lwIP netif, so WiFi stays the only route for Telegram
// and NTP. Static IPs on both ends: there's no DHCP server on a
// point-to-point link. A missing module is logged, not fatal -- the bot
// stays reachable and each command reports it.
void setupEthernet() {
  if (ETH_RST_PIN >= 0) {
    pinMode(ETH_RST_PIN, OUTPUT);
    digitalWrite(ETH_RST_PIN, LOW);
    delay(10);
    digitalWrite(ETH_RST_PIN, HIGH);
    delay(200); // W5500 needs time for its PLL to lock after reset
  }

  SPI.begin(ETH_SPI_SCK, ETH_SPI_MISO, ETH_SPI_MOSI, ETH_SPI_CS);
  Ethernet.init(ETH_SPI_CS);
  uint8_t mac[] = ETH_MAC;
  IPAddress none(0, 0, 0, 0);
  Ethernet.begin(mac, IPAddress(ETH_LOCAL_IP), none, none, IPAddress(ETH_SUBNET));

  if (Ethernet.hardwareStatus() == EthernetNoHardware) {
    Serial.println("Ethernet: no W5500 detected (check wiring); PC commands disabled.");
    ethReady = false;
    return;
  }
  ethUdp.begin(WOL_UDP_PORT);
  ethReady = true;

  // A hardware reset restarts the PHY's auto-negotiation (~1.5-3 s, longer
  // against a NIC in WOL standby at 10 Mbps). Give it a bounded wait so the
  // command that triggered a re-init doesn't see a spurious "link down";
  // a genuinely absent link (cable out, PC NIC unpowered) costs the full wait.
  unsigned long start = millis();
  while (Ethernet.linkStatus() != LinkON && millis() - start < ETH_LINK_WAIT_MS) {
    esp_task_wdt_reset();
    delay(50);
  }
  Serial.print("Ethernet: W5500 detected, IP ");
  Serial.print(Ethernet.localIP());
  Serial.println(Ethernet.linkStatus() == LinkON ? ", link up" : ", link down");
}

// The W5500 can lose its configuration long after boot (brownout, a loose
// RST/VCC wire) without the library noticing: hardwareStatus() is cached
// from init and ethReady stays true, so /wake would silently go nowhere --
// the same "dead after days, needs reset" failure the Telegram self-healing
// exists for. Reading the IP register back over SPI catches that (and a
// module that was missing at boot but is present now); re-init costs ~0.2 s.
bool ensureEthernet() {
  if (ethReady && Ethernet.localIP() == IPAddress(ETH_LOCAL_IP)) return true;
  Serial.println(ethReady ? "Ethernet: W5500 lost its configuration, re-initializing."
                          : "Ethernet: retrying W5500 init.");
  setupEthernet();
  // After the first successful init, the library's init() is a no-op and
  // hardwareStatus() is cached, so setupEthernet() can't tell a vanished
  // module from a present one. Read the IP back to be sure.
  if (ethReady && Ethernet.localIP() != IPAddress(ETH_LOCAL_IP)) {
    Serial.println("Ethernet: W5500 not responding after re-init (check wiring/power).");
    ethReady = false;
  }
  return ethReady;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  // Tells whether the last reboot was power-on, brownout, watchdog, panic...
  Serial.printf("Reset reason: %d\n", (int)esp_reset_reason());

  // Last-resort reboot if loop() ever stalls (setup() runs on the same task).
  esp_task_wdt_init(LOOP_WATCHDOG_TIMEOUT_S, true);
  esp_task_wdt_add(NULL);

#ifdef ENABLE_STATUS_LED
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);
  pinMode(ACTIVITY_LED_PIN, OUTPUT);
  digitalWrite(ACTIVITY_LED_PIN, LOW);
#endif

  connectWiFi();
  syncTime();

  // Pins Telegram's root CA instead of skipping TLS validation — see
  // include/telegram_ca_cert.h for details and how to update it.
  securedClient.setCACert(TELEGRAM_ROOT_CA);
  securedClient.setHandshakeTimeout(TELEGRAM_TLS_HANDSHAKE_TIMEOUT_S);
  bot.maxMessageLength = TELEGRAM_MAX_MESSAGE_LEN;

  setupEthernet();

  // Registers the "/" command-suggestion menu with Telegram. This is
  // server-side state on Telegram's end (persists regardless of device
  // resets) — redone on every boot just so it can never drift out of
  // sync with the commands handleCommand() actually supports.
  bool cmdsOk = bot.setMyCommands(
      "[{\"command\":\"wake\",\"description\":\"Send a WOL magic packet "
      "to the PC\"},"
      "{\"command\":\"status\",\"description\":\"Check if the PC is "
      "online\"},"
      "{\"command\":\"shutdown\",\"description\":\"Shut the PC down "
      "(then /shutdown_confirm)\"},"
      "{\"command\":\"shutdown_confirm\",\"description\":\"Confirm a "
      "pending /shutdown\"},"
      "{\"command\":\"whoami\",\"description\":\"Show your chat ID\"},"
      "{\"command\":\"help\",\"description\":\"Show available commands\"}]");
  Serial.println(cmdsOk ? "Command menu registered." : "Command menu registration failed.");

#ifdef ENABLE_STATUS_LED
  digitalWrite(STATUS_LED_PIN, HIGH);
#endif

  lastTelegramOk = millis();
  lastHealthCheck = millis();
  Serial.println("Bot ready.");
}

void loop() {
  esp_task_wdt_reset();

  if (WiFi.status() != WL_CONNECTED) {
    // Give the stack's own auto-reconnect a chance before forcing a full
    // reconnect; nothing below works without WiFi anyway.
    if (wifiLostAt == 0) {
      wifiLostAt = millis() | 1;
      Serial.println("WiFi lost.");
    } else if (millis() - wifiLostAt > WIFI_CONNECT_TIMEOUT_MS) {
      connectWiFi();
      securedClient.stop(); // old TLS socket is dead after a reconnect
      wifiLostAt = 0;
    }
    delay(100);
    return;
  }
  wifiLostAt = 0;

  if (millis() - lastPollTime > TELEGRAM_POLL_INTERVAL_MS) {
    int numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    while (numNewMessages) {
      lastTelegramOk = millis();
      handleNewMessages(numNewMessages);
      esp_task_wdt_reset();
      numNewMessages = bot.getUpdates(bot.last_message_received + 1);
    }
    lastPollTime = millis();
  }

  checkTelegramHealth();
}
