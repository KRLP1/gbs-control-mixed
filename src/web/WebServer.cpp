#include "WebServer.h"
#include <memory>
#include "../core/Globals.h"
#include "../web/SerialMirror.h"
#include "../web/WebSocketHandler.h" // webSocketEventHandler
#include "../web/WebOta.h"
#include "../config/WiFiConfig.h"
#include "../storage/PreferencesManager.h"
#include "../video/Scanlines.h"
#include "../../webui/build/webui_html.h"
#include "../core/slot.h"
#include <LittleFS.h>
#include <ArduinoOTA.h>
#ifdef ESP8266
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#else
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <ESPmDNS.h>
#endif

// Empty string for WiFi.begin() when no password
static const String emptyWiFiPassword = "";

// Firmware version for /ota/status (defined in gbs-control.ino via FirmwareVersion.h)
extern const char *FIRMWARE_VERSION;

// ETag for the embedded web UI served on "/" (backport from upstream 55cd933,
// adapted). The page is ~170 kB, so the browser is told to cache it and only
// revalidate with a tiny request (If-None-Match -> "304 Not Modified", no body).
// The tag is built from the blob length plus the build timestamp of this
// translation unit: webui_html.h is included only in this file, so any web UI
// change forces a recompile here and thus produces a new ETag. After a firmware
// update the browser therefore always fetches the new page, never a stale one.
// Spaces are replaced because RFC 9110 forbids them inside an ETag value.
// Computed once at boot (global-ctor time, same pattern as emptyWiFiPassword
// above); request handlers are dispatched one at a time, so no locking needed.
static const String webUiEtag = []() {
    String e = String("\"") + webui_html_len + "-" + __DATE__ + "-" + __TIME__ + "\"";
    e.replace(" ", "_");
    return e;
}();

// Lowest free heap (bytes) at which the handlers still start a LittleFS write
// (/slot/set, /slot/save). The generous 10k gates were far above what a write needs and
// hid the slot list exactly when the heap was low; this floor only prevents running out of
// memory inside the write.
static const uint32_t HEAP_FLOOR_FS_WRITE = 4000;

// Scratch buffer for the slot metadata file, used by the web handlers that read or rewrite it.
// At SLOTS_TOTAL entries this is 2304 bytes: too much for the stack of an async web handler on
// this part. It used to be new/delete per request, which churned 2.3k of heap every slot
// operation (LittleFS file objects + response buffers allocate around it): after a few
// /slot/save round trips the small-block heap fragmented enough to starve the websocket log
// and push the free heap below the 10k guards of the other handlers - restart/reset/backup
// then answered "false" until the heap slowly recovered. A static buffer in BSS fixes the
// fragmentation; the handlers are dispatched one at a time from the network stack, so no
// locking is needed.
static SlotMetaArray slotsScratch;

// Pointer into slotsScratch while a handler scope holds it (see SlotsScratch).
static SlotMetaArray *slotsObject = nullptr;

// Holds a reference to the static scratch buffer for the enclosing scope. Declare one at
// the top of a handler and check ok() before touching slotsObject (kept as the name the
// handler bodies already use, so they read unchanged).
struct SlotsScratch {
    SlotsScratch() { slotsObject = &slotsScratch; }
    ~SlotsScratch() { slotsObject = nullptr; }
    bool ok() const { return slotsObject != nullptr; }
};

void startWebserver()
{
    persWM.setApCredentials(ap_ssid, ap_password);
    persWM.onConnect([]() {
        SerialM.print(F("(WiFi): STA mode connected; IP: "));
        SerialM.println(WiFi.localIP().toString());
#ifdef ESP8266
        if (MDNS.begin(device_hostname.c_str(), WiFi.localIP())) { // MDNS request for <hostname>.local
            //Serial.println("MDNS started");
            MDNS.addService("http", "tcp", 80); // Add service to MDNS-SD
            MDNS.announce();
        }
#else
        if (MDNS.begin(device_hostname.c_str())) { // MDNS request for <hostname>.local
            //Serial.println("MDNS started");
            MDNS.addService("http", "tcp", 80); // Add service to MDNS-SD
            // MDNS.announce(); // Not needed on ESP32
        }
#endif
        SerialM.println("(WiFi): Access 'http://" + device_hostname + ":80' or 'http://" + device_hostname + ".local' (or device IP) in your browser");
    });
    persWM.onAp([]() {
        SerialM.println("(WiFi): AP mode (SSID: " + String(ap_ssid) + ", pass 'qqqqqqqq'): Access 'http://" + device_hostname + ".local' in your browser");
        // add mdns announce here as well?
    });

#ifdef ESP8266
    disconnectedEventHandler = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected &event) {
        Serial.print("Station disconnected, reason: ");
        Serial.println(event.reason);
    });
#else
    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
        Serial.print("Station disconnected, reason: ");
        Serial.println(info.wifi_sta_disconnected.reason);
    }, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
#endif

    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
        // ETag/304 revalidation: if the browser presents a matching If-None-Match,
        // reply with an empty 304 Not Modified instead of re-sending the ~170 kB
        // page (~200 bytes on air instead). header() returns an empty String when
        // the header is absent, which never matches, so a first visit (or a
        // disabled cache) simply takes the normal 200 path below.
        // This check sits intentionally in front of the free-heap gate: a 304
        // costs only a few hundred bytes, far less than a full page response.
        if (request->header("If-None-Match") == webUiEtag) {
            AsyncWebServerResponse *response = request->beginResponse(304);
            response->addHeader("ETag", webUiEtag);
            response->addHeader("Cache-Control", "no-cache");
            request->send(response);
            return;
        }
        //Serial.println("sending web page");
        if (ESP.getFreeHeap() > 10000) {
            AsyncWebServerResponse *response = request->beginResponse(200, "text/html", webui_html, webui_html_len);
            response->addHeader("Content-Encoding", "gzip");
            // ETag + no-cache: cache the page, but revalidate on every reload, so
            // an updated web UI (new ETag) is picked up immediately.
            response->addHeader("ETag", webUiEtag);
            response->addHeader("Cache-Control", "no-cache");
            request->send(response);
        }
    });

    server.on("/sc", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Same rationale as /uc: queueing one character must not depend on the
        // free heap - the recovery commands the user reaches for when the heap
        // is low all run through here too.
        int params = request->params();
        //Serial.print("got serial request params: ");
        //Serial.println(params);
        if (params > 0) {
            const AsyncWebParameter *p = request->getParam(0);
            //Serial.println(p->name());
            char cmd = p->name().charAt(0);
            if (cmd == ' ') cmd = '+';  // hack, problem with '+' command received via url param
            if (!serialCommandQueue.push(cmd)) {
                SerialM.deferLog(F("Warning: serial command queue full, dropping\n"));
            }
            request->send(200); // reply
        } else {
            request->send(503); // no command to queue at all
        }
    });

    server.on("/uc", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Restart/reset/preset-save commands ride this endpoint. The old 10k heap
        // gate here refused exactly the commands the user needs to recover from a
        // low-heap state (and the WebUI showed no error for the 503): pushing one
        // character into the queue costs a few bytes of stack, and the plain
        // 200/503 replies below allocate far less than a slots.bin rebuild, so the
        // command queueing runs unconditionally now. Only the payload-less reply
        // stays the same in both branches.
        int params = request->params();
        //Serial.print("got user request params: ");
        //Serial.println(params);
        if (params > 0) {
            const AsyncWebParameter *p = request->getParam(0);
            //Serial.println(p->name());
            if (!userCommandQueue.push(p->name().charAt(0))) {
                SerialM.deferLog(F("Warning: user command queue full, dropping\n"));
            }
            request->send(200); // reply
        } else {
            request->send(503); // no command to queue at all
        }
    });

    server.on("/wifi/connect", HTTP_POST, [](AsyncWebServerRequest *request) {
        AsyncWebServerResponse *response =
            request->beginResponse(200, "application/json", "true");
        request->send(response);

        // Temporarily enable persistence to save credentials (ESP8266 only)
        // Temporarily enable persistence to save credentials
#ifdef ESP8266
        WiFi.persistent(true);
#endif
        
        if (request->arg("n").length()) {     // n holds ssid
            String ssid = request->arg("n");
            String pass = request->arg("p");
#ifdef ESP32
            // On ESP32, WiFi.begin(..., false) does not reliably save to NVS.
            // Use direct ESP-IDF calls to force saving to flash.
            wifi_config_t conf;
            if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) {
                memset(&conf, 0, sizeof(conf));
            }

            memset(conf.sta.ssid, 0, sizeof(conf.sta.ssid));
            // ssid[32] needs no terminator; a 32 character SSID uses all bytes
            // (zeroed above, shorter SSIDs stay terminated).
            strncpy((char*)conf.sta.ssid, ssid.c_str(), sizeof(conf.sta.ssid));
            
            if (pass.length()) {
                memset(conf.sta.password, 0, sizeof(conf.sta.password));
                strncpy((char*)conf.sta.password, pass.c_str(), sizeof(conf.sta.password) - 1);
                conf.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
            } else {
                 memset(conf.sta.password, 0, sizeof(conf.sta.password));
                 conf.sta.threshold.authmode = WIFI_AUTH_OPEN;
            }
            
            esp_wifi_set_storage(WIFI_STORAGE_FLASH);
            esp_wifi_set_config(WIFI_IF_STA, &conf);
            
            SerialM.deferLog("Saved WiFi creds to NVS (ESP32) - Safe Method\n");
#else
            // ESP8266 logic
            // Backported from JuergenLeber/gbs-control: don't call WiFi.begin() here - it invokes
            // WiFi.mode(WIFI_STA) from within this lwIP/AsyncTCP callback while the response for
            // this very request is still being sent, which can tear down the AP and crash. Defer
            // the actual connect + persist to the main loop instead (see UserCommandHandler.cpp,
            // case 'u'), using the SDK's flash-writing calls there so persistence doesn't depend
            // on WiFi.persistent()/WiFi.begin() timing.
            pendingWifiSSID = ssid;
            pendingWifiPassword = pass.length() ? pass : emptyWiFiPassword;
#endif
        } else {
            WiFi.begin();
        }
        
        // Disable persistence again to avoid Core 3.1.x bug (ESP8266 only)
#ifdef ESP8266
        WiFi.persistent(false);
#endif

        // Through the queue instead of directly: otherwise a lost update against loop()
        if (!userCommandQueue.push('u')) {
            SerialM.deferLog(F("Warning: user command queue full, dropping\n"));
        }
    });
    server.on("/bin/slots.bin", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Static scratch buffer (see slotsScratch above): no heap allocation,
        // so the old 10k gate here only managed to hide the slot names behind a
        // "false" answer right when the heap was low - which is exactly when the
        // WebUI reloads the slots after a save and shows them as empty.
        SlotsScratch scratch;
        if (!scratch.ok()) {
            request->send(200, "application/json", "false");
            return;
        }
        File slotsBinaryFileRead = LittleFS.open(SLOTS_FILE, "r");

        if (!slotsBinaryFileRead) {
            File slotsBinaryFileWrite = LittleFS.open(SLOTS_FILE, "w");
            for (int i = 0; i < SLOTS_TOTAL; i++) {
                slotsObject->slot[i].slot = i;
                slotsObject->slot[i].presetID = 0;
                slotsObject->slot[i].scanlines = 0;
                slotsObject->slot[i].scanlinesStrength = 0;
                slotsObject->slot[i].wantVdsLineFilter = false;
                slotsObject->slot[i].wantStepResponse = true;
                slotsObject->slot[i].wantPeaking = true;
                strncpy(slotsObject->slot[i].name, EMPTY_SLOT_NAME, 25);
            }
            slotsBinaryFileWrite.write((byte *)slotsObject, sizeof(*slotsObject));
            slotsBinaryFileWrite.close();
        } else {
            slotsBinaryFileRead.close();
        }

        request->send(LittleFS, "/slots.bin", "application/octet-stream");
    });

    server.on("/slot/set", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Same rationale as /uc: slot selection is a one-character state
        // change plus a single LittleFS write - it must work while the heap is
        // low, otherwise the WebUI cannot even prepare a preset save. Only a floor
        // far below the old 10k gate stays: the LittleFS write itself needs about a
        // kilobyte, and below this the system is about to fail anyway.
        bool result = false;

        int params = request->params();

        if (params > 0 && ESP.getFreeHeap() > HEAP_FLOOR_FS_WRITE) {
            const AsyncWebParameter *slotParam = request->getParam(0);
            String slotParamValue = slotParam->value();
            char slotValue[2];
            slotParamValue.toCharArray(slotValue, sizeof(slotValue));
            // Same whitelist as the boot path. An empty value (or %00) gives
            // slotValue[0] == 0, which String::indexOf() would find as the
            // terminator, so it has to be excluded explicitly.
            if (slotParamValue.length() > 0 && slotValue[0] != '\0' &&
                slotIndexMap.indexOf(slotValue[0]) >= 0) {
                uopt->presetSlot = (uint8_t)slotValue[0];
                uopt->presetPreference = OutputCustomized;
                saveUserPrefs();
                result = true;
            }
        }

        request->send(200, "application/json", result ? "true" : "false");
    });

    server.on("/slot/save", HTTP_GET, [](AsyncWebServerRequest *request) {
        bool result = false;

        // Static scratch buffer (see slotsScratch above): this handler's real
        // cost is two LittleFS writes and one read, not heap - the old 10k gate
        // only refused the preset save when the heap was already low, which was
        // the state the user was trying to fix by saving a preset.
        int params = request->params();

        // same floor as /slot/set: far below the old 10k gate, only so that an
        // out-of-memory inside the LittleFS write cannot reset the device
        if (params >= 2 && ESP.getFreeHeap() > HEAP_FLOOR_FS_WRITE) {
            // index param - named instead of positional: independent of the order and
            // number of parameters (e.g. a cache buster at the end).
            // IMPORTANT: validate BEFORE any LittleFS access further below.
            const AsyncWebParameter *slotIndexParam = request->getParam("index");
            if (slotIndexParam == nullptr) {
                goto fail;
            }
            const long slotIndexValue = slotIndexParam->value().toInt();
            if (slotIndexValue < 0 || slotIndexValue >= SLOTS_TOTAL) {
                goto fail;
            }
            const uint8_t slotIndex = static_cast<uint8_t>(slotIndexValue);

            // name param
            const AsyncWebParameter *slotNameParam = request->getParam("name");
            if (slotNameParam == nullptr) {
                goto fail;
            }
            String slotName = slotNameParam->value();
            if (!slotName.length()) {
                goto fail; // empty name: do not overwrite the slot with an unnamed one
            }

            SlotsScratch scratch;
            if (!scratch.ok()) {
                request->send(200, "application/json", "false");
                return;
            }
            File slotsBinaryFileRead = LittleFS.open(SLOTS_FILE, "r");
            size_t slotsRead = slotsBinaryFileRead
                ? slotsBinaryFileRead.read((byte *)slotsObject, sizeof(*slotsObject))
                : 0;
            if (slotsBinaryFileRead) {
                slotsBinaryFileRead.close();
            }

            // A file that is missing, truncated or written by a build with a different
            // SLOTS_TOTAL leaves part of slotsObject as stack garbage - and the whole struct
            // is written back below, so that garbage would become the new slot file.
            // Rebuild from scratch rather than persisting it.
            if (slotsRead != sizeof(*slotsObject)) {
                File slotsBinaryFileWrite = LittleFS.open(SLOTS_FILE, "w");

                for (int i = 0; i < SLOTS_TOTAL; i++) {
                    slotsObject->slot[i].slot = i;
                    slotsObject->slot[i].presetID = 0;
                    slotsObject->slot[i].scanlines = 0;
                    slotsObject->slot[i].scanlinesStrength = 0;
                    slotsObject->slot[i].wantVdsLineFilter = false;
                    slotsObject->slot[i].wantStepResponse = true;
                    slotsObject->slot[i].wantPeaking = true;
                    strncpy(slotsObject->slot[i].name, EMPTY_SLOT_NAME, 25);
                }

                slotsBinaryFileWrite.write((byte *)slotsObject, sizeof(*slotsObject));
                slotsBinaryFileWrite.close();
            }

            char emptySlotName[25] = "                        ";
            strncpy(slotsObject->slot[slotIndex].name, emptySlotName, 25);

            slotsObject->slot[slotIndex].slot = slotIndex;
            slotName.toCharArray(slotsObject->slot[slotIndex].name, sizeof(slotsObject->slot[slotIndex].name));
            slotsObject->slot[slotIndex].presetID = rto->presetID;
            slotsObject->slot[slotIndex].scanlines = uopt->wantScanlines;
            slotsObject->slot[slotIndex].scanlinesStrength = uopt->scanlineStrength;
            slotsObject->slot[slotIndex].wantVdsLineFilter = uopt->wantVdsLineFilter;
            slotsObject->slot[slotIndex].wantStepResponse = uopt->wantStepResponse;
            slotsObject->slot[slotIndex].wantPeaking = uopt->wantPeaking;

            File slotsBinaryOutputFile = LittleFS.open(SLOTS_FILE, "w");
            slotsBinaryOutputFile.write((byte *)slotsObject, sizeof(*slotsObject));
            slotsBinaryOutputFile.close();

            result = true;
        }

        fail:
        request->send(200, "application/json", result ? "true" : "false");
    });

    server.on("/slot/remove", HTTP_GET, [](AsyncWebServerRequest *request) {
        bool result = false;
        int params = request->params();
        if (params > 0)
        {
            const AsyncWebParameter *p = request->getParam(0); // only valid once params > 0
            char param = p->name().charAt(0);
            if (param == '0')
            {
                SerialM.deferLog("Wait...\n");
                result = true;
            }
            else
            {
                // Static scratch buffer (slotsScratch): the old new/delete per
                // request fragmented the heap after a few slot operations.
                SlotsScratch scratch;
                if (!scratch.ok()) {
                    request->send(200, "application/json", "false");
                    return;
                }

                Ascii8 slot = uopt->presetSlot;
                Ascii8 nextSlot;
                auto currentSlot = slotIndexMap.indexOf(slot);

                File slotsBinaryFileRead = LittleFS.open(SLOTS_FILE, "r");
                size_t slotsRead = slotsBinaryFileRead
                    ? slotsBinaryFileRead.read((byte *)slotsObject, sizeof(*slotsObject))
                    : 0;
                if (slotsBinaryFileRead) {
                    slotsBinaryFileRead.close();
                }

                // SAFETY NET: when slot metadata is unreadable, still allow file deletion.
                // Only the slot-shift logic (which requires valid metadata) is skipped.
                // With the scratch buffer fix above, this should rarely trigger - it catches
                // genuinely corrupted metadata files.
                bool slotsMetadataOk = (currentSlot >= 0 && slotsRead == sizeof(*slotsObject));
                if (!slotsMetadataOk) {
                    SerialM.deferLog(F("slot remove: slot data unreadable, forcing delete\n"));
                }
                String slotName = slotsMetadataOk
                    ? String(slotsObject->slot[currentSlot].name)
                    : String("(unknown)");

                // remove preset files (always, even if metadata is unreadable)
                LittleFS.remove("/preset_ntsc." + String((char)slot));
                LittleFS.remove("/preset_pal." + String((char)slot));
                LittleFS.remove("/preset_ntsc_480p." + String((char)slot));
                LittleFS.remove("/preset_pal_576p." + String((char)slot));
                LittleFS.remove("/preset_ntsc_720p." + String((char)slot));
                LittleFS.remove("/preset_ntsc_1080p." + String((char)slot));
                LittleFS.remove("/preset_medium_res." + String((char)slot));
                LittleFS.remove("/preset_vga_upscale." + String((char)slot));
                LittleFS.remove("/preset_unknown." + String((char)slot));

                if (slotsMetadataOk) {
                    // Only shift slots when metadata is valid
                    uint8_t loopCount = 0;
                    uint8_t flag = 1;
                    // shifting the remaining slots down reads one entry ahead, so it has to stop
                    // before that read leaves the array - slot[] holds SLOTS_TOTAL entries
                    while (flag != 0 && (currentSlot + loopCount + 1) < SLOTS_TOTAL)
                    {
                        slot = slotIndexMap[currentSlot + loopCount];
                        nextSlot = slotIndexMap[currentSlot + loopCount + 1];
                        flag = 0;
                        flag += LittleFS.rename("/preset_ntsc." + String((char)(nextSlot)), "/preset_ntsc." + String((char)slot));
                        flag += LittleFS.rename("/preset_pal." + String((char)(nextSlot)), "/preset_pal." + String((char)slot));
                        flag += LittleFS.rename("/preset_ntsc_480p." + String((char)(nextSlot)), "/preset_ntsc_480p." + String((char)slot));
                        flag += LittleFS.rename("/preset_pal_576p." + String((char)(nextSlot)), "/preset_pal_576p." + String((char)slot));
                        flag += LittleFS.rename("/preset_ntsc_720p." + String((char)(nextSlot)), "/preset_ntsc_720p." + String((char)slot));
                        flag += LittleFS.rename("/preset_ntsc_1080p." + String((char)(nextSlot)), "/preset_ntsc_1080p." + String((char)slot));
                        flag += LittleFS.rename("/preset_medium_res." + String((char)(nextSlot)), "/preset_medium_res." + String((char)slot));
                        flag += LittleFS.rename("/preset_vga_upscale." + String((char)(nextSlot)), "/preset_vga_upscale." + String((char)slot));
                        flag += LittleFS.rename("/preset_unknown." + String((char)(nextSlot)), "/preset_unknown." + String((char)slot));

                        slotsObject->slot[currentSlot + loopCount].slot = slotsObject->slot[currentSlot + loopCount + 1].slot;
                        slotsObject->slot[currentSlot + loopCount].presetID = slotsObject->slot[currentSlot + loopCount + 1].presetID;
                        slotsObject->slot[currentSlot + loopCount].scanlines = slotsObject->slot[currentSlot + loopCount + 1].scanlines;
                        slotsObject->slot[currentSlot + loopCount].scanlinesStrength = slotsObject->slot[currentSlot + loopCount + 1].scanlinesStrength;
                        slotsObject->slot[currentSlot + loopCount].wantVdsLineFilter = slotsObject->slot[currentSlot + loopCount + 1].wantVdsLineFilter;
                        slotsObject->slot[currentSlot + loopCount].wantStepResponse = slotsObject->slot[currentSlot + loopCount + 1].wantStepResponse;
                        slotsObject->slot[currentSlot + loopCount].wantPeaking = slotsObject->slot[currentSlot + loopCount + 1].wantPeaking;
                        // slotsObject->slot[currentSlot + loopCount].name = slotsObject->slot[currentSlot + loopCount + 1].name;
                        strncpy(slotsObject->slot[currentSlot + loopCount].name, slotsObject->slot[currentSlot + loopCount + 1].name, 25);
                        loopCount++;
                    }

                    File slotsBinaryFileWrite = LittleFS.open(SLOTS_FILE, "w");
                    slotsBinaryFileWrite.write((byte *)slotsObject, sizeof(*slotsObject));
                    slotsBinaryFileWrite.close();
                }

                String removedMsg = "Preset \"" + slotName + "\" removed\n";
                SerialM.deferLog(removedMsg.c_str());
                result = true;
            }
        }

        request->send(200, "application/json", result ? "true" : "false");
    });

    server.on("/filesystem/upload", HTTP_GET, [](AsyncWebServerRequest *request) {
        request->send(200, "application/json", "true");
    });

    server.on(
        "/filesystem/upload", HTTP_POST,
        [](AsyncWebServerRequest *request) { request->send(200, "application/json", "true"); },
        [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
            if (!index) {
                if (filename.startsWith("/")) {
                    request->_tempFile = LittleFS.open(filename, "w");
                } else {
                    request->_tempFile = LittleFS.open("/" + filename, "w");
                }
            }
            if (len) {
                request->_tempFile.write(data, len);
            }
            if (final) {
                request->_tempFile.close();
            }
        });

    server.on("/filesystem/download", HTTP_GET, [](AsyncWebServerRequest *request) {
        // The backup button downloads every LittleFS file through here, including
        // the raw binary presets (slots.bin, preset_*.X). The old path used
        // request->send(LittleFS, ...) - an AsyncFileResponse with its own
        // ~3k allocation - behind a 10k heap gate: when the heap was low (which
        // the old per-click preference saves caused reliably), the handler
        // answered the literal string "false" instead of the file, and the
        // backup contained 5-byte placeholder files. Serving in 256-byte stack
        // chunks avoids the big allocation, so this no longer depends on the
        // free heap and the backup works even while the heap is low.
        // On ESP32 query parameter ordering and unnamed params (e.g. cache-busters
        // like "&176...") can make getParam(0) unreliable. Resolve by *name*.
        if (request->hasParam("file")) {
            String path = request->getParam("file")->value();
            if (!path.startsWith("/")) {
                path = "/" + path;
            }
            File f = LittleFS.open(path, "r");
            if (!f) {
                request->send(200, "application/json", "false");
                return;
            }
            // cap at 4 kB: config files are ~30 bytes, binary presets ~2.6 kB;
            // anything larger would not be a backup file anyway
            const size_t sendLen = f.size() > 4096 ? 4096 : f.size();
            AsyncWebServerResponse *response = request->beginChunkedResponse("application/octet-stream",
                [f, sendLen](uint8_t *buffer, size_t maxLen, size_t index) mutable -> size_t {
                (void)index; // sequential reads from the current position
                const size_t sent = f.position();
                if (sent >= sendLen) {
                    return 0; // end of stream
                }
                size_t toRead = sendLen - sent;
                if (toRead > maxLen) toRead = maxLen;
                const size_t read = f.read(buffer, toRead);
                return read; // 0 on failure also ends the stream
            });
            response->addHeader("Cache-Control", "no-store");
            request->send(response);
        } else {
            request->send(200, "application/json", "false");
        }
    });

    server.on("/filesystem/dir", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Backup needs this list first, so it must not refuse on a low heap either.
        // The JSON array is streamed name by name in chunks: constant memory however
        // many files exist (every saved preset adds one file per video mode). The old
        // fixed 512 byte buffer silently cut the list after ~25 names, so a backup
        // taken with many presets was missing files without any warning.
        struct DirState {
#ifdef ESP8266
            Dir dir;
#else
            File root;
            File file;
#endif
            char pending[80];     // formatted entry, may span several chunks
            size_t pendingLen = 0;
            size_t pendingOff = 0;
            bool started = false;  // '[' written
            bool finished = false; // ']' written
            bool first = true;     // no entry written yet (no leading comma)
        };
        // shared_ptr: the response owns the state, so it is released (and the directory
        // closed) even when the client disconnects before the last chunk was requested
        auto st = std::make_shared<DirState>();
#ifdef ESP8266
        st->dir = LittleFS.openDir("/");
#else
        st->root = LittleFS.open("/");
        st->file = st->root.openNextFile();
#endif
        AsyncWebServerResponse *response = request->beginChunkedResponse("application/json",
            [st](uint8_t *buffer, size_t maxLen, size_t index) mutable -> size_t {
            (void)index; // sequential, state is kept in st
            size_t pos = 0;
            if (!st->started) {
                if (maxLen == 0) {
                    return 0;
                }
                buffer[pos++] = '[';
                st->started = true;
            }
            while (pos < maxLen) {
                if (st->pendingOff >= st->pendingLen) {
                    // current entry fully delivered: fetch the next one
                    st->pendingOff = 0;
                    st->pendingLen = 0;
                    if (st->finished) {
                        break;
                    }
                    String name;
                    bool have = false;
#ifdef ESP8266
                    if (st->dir.next()) {
                        name = st->dir.fileName();
                        have = true;
                    }
#else
                    if (st->file) {
                        name = st->file.name();
                        have = true;
                        st->file = st->root.openNextFile();
                    }
#endif
                    if (!have) {
                        buffer[pos++] = ']';
                        st->finished = true;
                        continue;
                    }
                    if (!name.startsWith("/")) {
                        name = "/" + name;
                    }
                    char *e = st->pending;
                    const size_t cap = sizeof(st->pending);
                    size_t n = 0;
                    if (!st->first) {
                        e[n++] = ',';
                    }
                    e[n++] = '"';
                    for (size_t i = 0; i < name.length() && n + 3 < cap; i++) {
                        const char c = name.charAt(i);
                        if (c == '"' || c == '\\') {
                            e[n++] = '\\'; // keep the JSON valid for odd file names
                        }
                        e[n++] = c;
                    }
                    e[n++] = '"';
                    st->pendingLen = n;
                    st->first = false;
                }
                size_t chunk = st->pendingLen - st->pendingOff;
                if (chunk > maxLen - pos) {
                    chunk = maxLen - pos;
                }
                memcpy(buffer + pos, st->pending + st->pendingOff, chunk);
                pos += chunk;
                st->pendingOff += chunk;
            }
            return pos; // 0 only after the closing ']' was delivered: end of stream
        });
        response->addHeader("Cache-Control", "no-store");
        request->send(response);
    });

    server.on("/wifi/status", HTTP_GET, [](AsyncWebServerRequest *request) {
        WiFiMode_t wifiMode = WiFi.getMode();
        request->send(200, "application/json", wifiMode == WIFI_AP ? "{\"mode\":\"ap\"}" : "{\"mode\":\"sta\",\"ssid\":\"" + WiFi.SSID() + "\"}");
    });

    server.on("/hostname/get", HTTP_GET, [](AsyncWebServerRequest *request) {
        request->send(200, "application/json", "{\"hostname\":\"" + device_hostname + "\"}");
    });

    server.on("/hostname/set", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (request->hasParam("h", true)) {
            String hn = request->getParam("h", true)->value();
            hn.trim();
            bool valid = hn.length() > 0 && hn.length() <= 32;
            for (size_t i = 0; i < hn.length() && valid; i++) {
                char c = hn.charAt(i);
                if (!isAlphaNumeric(c) && c != '-') valid = false;
            }
            if (valid && hn.charAt(0) != '-' && hn.charAt(hn.length() - 1) != '-') {
                File fh = LittleFS.open("/hostname.txt", "w");
                if (fh) {
                    fh.print(hn);
                    fh.close();
                    device_hostname = hn;
                }
                request->send(200, "application/json", "{\"hostname\":\"" + hn + "\"}");
                // Through the queue instead of directly (same reason as /wifi/connect)
                if (!userCommandQueue.push('a')) {
                    SerialM.deferLog(F("Warning: user command queue full, dropping\n"));
                }
                return;
            }
        }
        request->send(400, "application/json", "{\"error\":\"invalid hostname\"}");
    });

    // Deliberately without the free heap check the other handlers use: this is what is left to
    // read when the heap is the problem. The websocket log stands down below 10k free (see
    // SerialMirror), which empties the debug window, and this stays reachable below that.
    server.on("/status/get", HTTP_GET, [](AsyncWebServerRequest *request) {
        char buf[224];
#ifdef ESP8266
        snprintf_P(buf, sizeof(buf),
            PSTR("{\"heap\":%u,\"heapFrag\":%u,\"maxBlock\":%u,\"uptime\":%lu,\"wsClients\":%d,\"resetReason\":\"%s\",\"lang\":\"%s\"}"),
            ESP.getFreeHeap(), ESP.getHeapFragmentation(), ESP.getMaxFreeBlockSize(),
            millis() / 1000, webSocket.connectedClients(), ESP.getResetReason().c_str(),
            uopt->menuLanguage == 1 ? "en" : "de");
#else
        // ESP32's EspClass has no getHeapFragmentation()/getMaxFreeBlockSize()/getResetReason()
        // equivalents in the Arduino core; report what the IDF heap allocator and reset-reason
        // API give us instead so this endpoint stays available on both platforms.
        esp_reset_reason_t resetReason = esp_reset_reason();
        const char *resetReasonStr = "UNKNOWN";
        switch (resetReason) {
            case ESP_RST_POWERON:   resetReasonStr = "POWERON"; break;
            case ESP_RST_SW:        resetReasonStr = "SW"; break;
            case ESP_RST_PANIC:     resetReasonStr = "PANIC"; break;
            case ESP_RST_INT_WDT:   resetReasonStr = "INT_WDT"; break;
            case ESP_RST_TASK_WDT:  resetReasonStr = "TASK_WDT"; break;
            case ESP_RST_WDT:       resetReasonStr = "WDT"; break;
            case ESP_RST_BROWNOUT:  resetReasonStr = "BROWNOUT"; break;
            default: break;
        }
        snprintf_P(buf, sizeof(buf),
            PSTR("{\"heap\":%u,\"heapFrag\":%u,\"maxBlock\":%u,\"uptime\":%lu,\"wsClients\":%d,\"resetReason\":\"%s\",\"lang\":\"%s\"}"),
            (unsigned)ESP.getFreeHeap(), (unsigned)0, (unsigned)ESP.getMaxAllocHeap(),
            millis() / 1000, webSocket.connectedClients(), resetReasonStr,
            uopt->menuLanguage == 1 ? "en" : "de");
#endif
        request->send(200, "application/json", buf);
    });

    server.on("/ota/status", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Deliberately without the free heap gate (same reasoning as /status/get):
        // this is the endpoint the web UI polls while an online update runs, and
        // it must stay readable exactly when heap is tight.
        char buf[224];
        snprintf_P(buf, sizeof(buf),
            PSTR("{\"state\":%u,\"progress\":%u,\"err\":%u,\"current\":\"%s\",\"latest\":\"%s\"}"),
            (unsigned)webOtaStatus.state, (unsigned)webOtaStatus.progress,
            (unsigned)webOtaStatus.err, FIRMWARE_VERSION, webOtaStatus.latestVersion);
        request->send(200, "application/json", buf);
    });

    server.on("/ota/check", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Only latches the request; the check itself runs in loop() context
        // (webOtaProcess) with the web services suspended, like the OLED flow.
        bool started = webOtaRequest(WEB_OTA_ACTION_CHECK);
        request->send(200, "application/json", started ? "{\"started\":true}" : "{\"started\":false}");
    });

    server.on("/ota/update", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Same latch pattern as /ota/check. performUpdate() itself refuses to
        // run without a preceding successful check (FirmwareUpdater guard).
        bool started = webOtaRequest(WEB_OTA_ACTION_UPDATE);
        request->send(200, "application/json", started ? "{\"started\":true}" : "{\"started\":false}");
    });

    server.on("/gbs/restore-filters", HTTP_GET, [](AsyncWebServerRequest *request) {
        // Only queue the command: I2C (disableScanlines) and LittleFS (reading slots.bin,
        // saveUserPrefs) belong in the loop() context, not in the async task.
        if (userCommandQueue.push('V')) {
            request->send(200, "application/json", "true");
        } else {
            request->send(200, "application/json", "false");
        }
    });

    // Device language switch (WebUI): stores uopt->menuLanguage (#22) so the OLED
    // menu picks it up after the next restart. The WebUI applies its own translation
    // immediately client-side. Saving the preferences (LittleFS) belongs in the
    // loop() context, not in the async task, so only the command is queued here
    // (handled by handleType2Command(), same as /gbs/restore-filters).
    server.on("/lang/set", HTTP_GET, [](AsyncWebServerRequest *request) {
        bool result = false;
        if (request->hasParam("l")) {
            String l = request->getParam("l")->value();
            if (l == "en" || l == "1") {
                result = userCommandQueue.push('I');
            } else if (l == "de" || l == "0") {
                result = userCommandQueue.push('J');
            }
        }
        request->send(200, "application/json", result ? "true" : "false");
    });

    server.on("/gbs/set/sharpness", HTTP_GET, [](AsyncWebServerRequest *request) {
        // /gbs/set/sharpness?N with N = 0..32 (decimal); 32 = "Stark"/max
        // (full LB/LH 0x3f register width, the old peaking level 3).
        // Anything else is rejected.
        bool queued = false;
        if (request->params() > 0) {
            const String v = request->getParam(0)->name();
            char *end = nullptr;
            const long parsed = strtol(v.c_str(), &end, 10);
            if (v.length() > 0 && end != nullptr && *end == '\0' && parsed >= 0 && parsed <= 32) {
                queued = userValueQueue.push('Y', (uint8_t)parsed);
            }
        }
        request->send(queued ? 200 : 503, "application/json", queued ? "true" : "false");
    });

    // Set scanline strength as hex (/gbs/set/scanlinestrength?30): 0x00..0x7C switches the
    // scanlines on with that strength (0x00 = strongest), 0x7f switches them off.
    // Anything else is rejected.
    server.on("/gbs/set/scanlinestrength", HTTP_GET, [](AsyncWebServerRequest *request) {
        bool queued = false;
        if (request->params() > 0) {
            const String v = request->getParam(0)->name();
            char *end = nullptr;
            const long parsed = strtol(v.c_str(), &end, 16);
            if (v.length() > 0 && end != nullptr && *end == '\0' && parsed >= 0x00 && (parsed <= SCANLINES_MAX_STRENGTH_VALUE || parsed == SCANLINES_OFF_VALUE)) {
                queued = userValueQueue.push('y', (uint8_t)parsed);
            }
        }
        request->send(queued ? 200 : 503, "application/json", queued ? "true" : "false");
    });

    //webSocket.onEvent(webSocketEvent);

    persWM.setConnectNonBlock(true);
#ifdef ESP32
    // ESP32: WiFi.SSID() is the *currently connected* SSID, not the saved one.
    // Use the stored STA config to decide whether to attempt STA or go AP immediately.
    bool hasStoredStaConfig = false;
    {
        wifi_config_t conf;
        memset(&conf, 0, sizeof(conf));
        // Ensure driver is initialized so esp_wifi_get_config works reliably
        WiFi.mode(WIFI_STA);
        delay(10);
        if (esp_wifi_get_config(WIFI_IF_STA, &conf) == ESP_OK && conf.sta.ssid[0] != 0) {
            hasStoredStaConfig = true;
        }
        // PersWiFiManager will reconfigure modes as needed
        WiFi.mode(WIFI_OFF);
        delay(10);
    }
    if (!hasStoredStaConfig) {
        persWM.setupWiFiHandlers();
        persWM.startApMode();
    } else {
        persWM.begin(); // first try connecting to stored network, go AP mode after timeout
    }
#else
    if (WiFi.SSID().length() == 0) {
        // no stored network to connect to > start AP mode right away
        persWM.setupWiFiHandlers();
        persWM.startApMode();
    } else {
        persWM.begin(); // first try connecting to stored network, go AP mode after timeout
    }
#endif

    webSocket.onEvent(webSocketEventHandler); // pong tracking
    server.begin();                          // Webserver for the site
    webSocket.begin();                       // Websocket for interaction
    // Heartbeat: enableHeartbeat() is compiled out in ESP8266 ASYNC mode
    // (WebSocketsServer.cpp handleClientData). App-level replacement.
    yield();

#ifdef HAVE_PINGER_LIBRARY
    // pinger library
    pinger.OnReceive([](const PingerResponse &response) {
        if (response.ReceivedResponse) {
            Serial.printf(
                "Reply from %s: time=%lums\n",
                response.DestIPAddress.toString().c_str(),
                response.ResponseTime);

            pingLastTime = millis() - 900; // produce a fast stream of pings if connection is good
        } else {
            Serial.printf("Request timed out.\n");
        }

        // Return true to continue the ping sequence.
        // If current event returns false, the ping sequence is interrupted.
        return true;
    });

    pinger.OnEnd([](const PingerResponse &response) {
        // detailed info not necessary
        return true;
    });
#endif
}

void initUpdateOTA()
{
    ArduinoOTA.setHostname("GBS OTA");

    // ArduinoOTA.setPassword("admin");
    // Password can be set with it's md5 value as well
    // MD5(admin) = 21232f297a57a5a743894a0e4a801fc3
    //ArduinoOTA.setPasswordHash("21232f297a57a5a743894a0e4a801fc3");

    // update: no password is as (in)secure as this publicly stated hash..
    // rely on the user having to enable the OTA feature on the web ui

    ArduinoOTA.onStart([]() {
        String type;
        if (ArduinoOTA.getCommand() == U_FLASH)
            type = "sketch";
        else // U_LittleFS
            type = "filesystem";

        // NOTE: if updating LittleFS this would be the place to unmount LittleFS using LittleFS.end()
        LittleFS.end();
        SerialM.println("Start updating " + type);
    });
    ArduinoOTA.onEnd([]() {
        SerialM.println("\nEnd");
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        SerialM.printf("Progress: %u%%\r", (progress / (total / 100)));
    });
    ArduinoOTA.onError([](ota_error_t error) {
        SerialM.printf("Error[%u]: ", error);
        if (error == OTA_AUTH_ERROR)
            SerialM.println("Auth Failed");
        else if (error == OTA_BEGIN_ERROR)
            SerialM.println("Begin Failed");
        else if (error == OTA_CONNECT_ERROR)
            SerialM.println("Connect Failed");
        else if (error == OTA_RECEIVE_ERROR)
            SerialM.println("Receive Failed");
        else if (error == OTA_END_ERROR)
            SerialM.println("End Failed");
    });
    ArduinoOTA.begin();
    yield();
}
