// =============================================================================
// ESP32 Oscilloscope Clock v2.0 – WLAN: Verbindung, Protokoll, mDNS mit freiem Namen, Setup-WLAN
// Teil des Sketches: Die Arduino-IDE hängt alle .ino-Dateien des Ordners in
// alphabetischer Reihenfolge an die Hauptdatei an (ein gemeinsames Programm).
// Deshalb die Buchstaben am Anfang der Dateinamen – sie legen die Reihenfolge fest.
// =============================================================================

//*****************************************************************************
// WLAN (Core 0)
//*****************************************************************************

// ---- Im Webinterface gespeicherte WLANs ---------------------------------------
// WLANs werden ausschließlich im Webinterface eingetragen (bis zu
// WEB_MAX_NETWORKS Netze). Sie liegen im Flash (NVS, Namensraum "scopeclock",
// Schlüssel netn, net_s0…, net_p0…) und bleiben auch nach einem Update erhalten.
static StoredNet    s_webNets[WEB_MAX_NETWORKS];
static volatile int s_webNetCount = 0;   // gültige Einträge in s_webNets (erst Eintrag füllen, dann erhöhen)
static bool         s_apActive    = false; // Setup-WLAN offen (siehe webApManage)

// Abstimmung zwischen wifiTask und Webserver (beide auf Core 0):
//   s_multiCount   so viele Einträge aus s_webNets kennt WiFiMulti schon. Neue Netze
//                  trägt NUR der wifiTask ein – WiFiMulti ist nicht threadsicher, und
//                  addAP() aus dem Webserver während wifiMulti.run() könnte abstürzen.
//   s_multiBusy    wifiTask sucht/verbindet gerade (wifiMulti.run läuft)
//   s_webScanUntil Webinterface sucht Netze: wifiTask pausiert bis dahin, sonst würde
//                  seine eigene Suche die Ergebnisse der Seite löschen
static int               s_multiCount   = 0;
static volatile bool     s_multiBusy    = false;
static volatile uint32_t s_webScanUntil = 0;

// Im Webinterface gespeicherte WLANs aus dem NVS laden
static void webNetsLoad()
{
  Preferences p;
  s_webNetCount = 0;
  if (!p.begin("scopeclock", true)) return;
  const int n = p.getUChar("netn", 0);
  for (int i = 0; i < n && i < WEB_MAX_NETWORKS; i++) {
    char k[12];
    snprintf(k, sizeof(k), "net_s%d", i); p.getString(k, s_webNets[s_webNetCount].ssid, sizeof(s_webNets[0].ssid));
    snprintf(k, sizeof(k), "net_p%d", i); p.getString(k, s_webNets[s_webNetCount].pw,   sizeof(s_webNets[0].pw));
    if (s_webNets[s_webNetCount].ssid[0]) s_webNetCount = s_webNetCount + 1;
  }
  p.end();
}

// Im Webinterface gespeicherte WLANs ins NVS schreiben
static void webNetsSave()
{
  Preferences p;
  if (!p.begin("scopeclock", false)) return;
  for (int i = 0; i < WEB_MAX_NETWORKS; i++) {
    char k[12];
    snprintf(k, sizeof(k), "net_s%d", i);
    if (i < s_webNetCount) p.putString(k, s_webNets[i].ssid); else p.remove(k);
    snprintf(k, sizeof(k), "net_p%d", i);
    if (i < s_webNetCount) p.putString(k, s_webNets[i].pw);   else p.remove(k);
  }
  p.putUChar("netn", (uint8_t)s_webNetCount);
  p.end();
}

// true, sobald mindestens ein WLAN im Webinterface eingetragen ist
static bool wifiConfigured() { return s_webNetCount > 0; }

// Hält die WLAN-Verbindung. Läuft als eigener Task, weil WiFiMulti::run()
// zuerst einen Scan macht und dabei mehrere Sekunden blockiert – im uiTask
// würde das OLED so lange stehen bleiben.
// Ablauf: neue Netze bei WiFiMulti eintragen → nicht verbunden: alle Netze
// scannen → mit dem stärksten bekannten verbinden (max. 10 s) → alle 2 s
// Verbindung prüfen. Ohne bekanntes Netz wartet der Task, bis im Webinterface
// eins eingetragen wird.
// Ist jemand mit dem Setup-WLAN verbunden, wird nur alle 60 s ein Versuch
// gemacht: Jeder Versuch wechselt kurz den Funkkanal und kann das Handy aus dem
// Setup-WLAN werfen.
static void wifiTask(void *)
{
  uint32_t lastTry = 0;
  for (;;) {
    while (s_multiCount < s_webNetCount) {               // neu eingetragene Netze übernehmen
      wifiMulti.addAP(s_webNets[s_multiCount].ssid, s_webNets[s_multiCount].pw);
      s_multiCount++;
    }
    const uint32_t now = millis();
    const bool webScan  = (int32_t)(s_webScanUntil - now) > 0;
    const bool apGuests = s_apActive && WiFi.softAPgetStationNum() > 0;
    if (wifiConfigured() && WiFi.status() != WL_CONNECTED && !webScan &&
        (!apGuests || lastTry == 0 || now - lastTry >= 60000UL)) {
      s_multiBusy = true;
      wifiMulti.run(10000);
      s_multiBusy = false;
      lastTry = millis();
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
}

static void webStart();                     // siehe Abschnitt "Webinterface"
static void oledSetFlip(bool flip);         // siehe Abschnitt "OLED"

// Initialisiert WLAN, NTP und das Webinterface. Muss vom uiTask (Core 0) aus
// aufgerufen werden: Der WLAN-Treiber legt seine Interrupts auf dem
// aufrufenden Kern an, und sie sollen den Zeichenpfad auf Core 1 nicht stören.
static volatile uint8_t s_discReason = 0;   // Grund der letzten WLAN-Trennung (wifi_err_reason_t), 0 = unbekannt

static void wifiStart()
{
  // Grund jeder Trennung merken – erscheint im Protokoll bei „Verbindung verloren“
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) { s_discReason = info.wifi_sta_disconnected.reason; },
               ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.mode(WIFI_STA);                 // Client; das Setup-WLAN kommt bei Bedarf dazu
  WiFi.setSleep(false);                // kein Modem-Stromsparen: stabilere Verbindung (weniger BEACON_TIMEOUT), ca. 0,1 W mehr
                                       // (Ausnahme Messbetrieb, siehe wifiPowerUpdate)
  WiFi.setHostname(s_host);            // Name in der Geräteliste des Routers (Einstellungen → System)

  // Gespeicherte Netze laden (bei WiFiMulti trägt sie der wifiTask ein)
  webNetsLoad();
  for (int i = 0; i < s_webNetCount; i++) {
    logMsg(tr("[WiFi] bekanntes Netz: \"%s\"", "[WiFi] known network: \"%s\""), s_webNets[i].ssid);   // Passwort wird nie ausgegeben
  }
  if (!wifiConfigured())
    logMsg(tr("[WiFi] noch kein WLAN eingetragen – Einrichtung ueber das Setup-WLAN \"%s\"", "[WiFi] no network configured yet – set up via the setup network \"%s\""), WEB_SETUP_AP_SSID);

  // NTP: configTzTime() setzt die Zeitzone (inkl. Sommerzeitregel) und startet
  // den SNTP-Client im Hintergrund. Er wartet selbstständig, bis das WLAN steht,
  // und synchronisiert danach alle NTP_SYNC_INTERVAL_MS erneut.
  sntp_set_time_sync_notification_cb(onNtpSync);
  sntp_set_sync_interval(NTP_SYNC_INTERVAL_MS);
  configTzTime(s_tz, s_ntpServer, NTP_SERVER_2, NTP_SERVER_3);

  xTaskCreatePinnedToCore(wifiTask, "wifi", 4096, nullptr, 1, &wifiTaskHandle, UI_CORE);
  webStart();
}

// true, wenn der letzte NTP-Abgleich länger als 2 Intervalle zurückliegt
static bool ntpOverdue()
{
  return g_ntpSynced && time(nullptr) - lastSyncEpoch() > (time_t)(2 * NTP_SYNC_INTERVAL_MS / 1000UL);
}

// mDNS (http://<name>.local) mit freiem Namen starten. Mehrere Uhren im selben WLAN:
// ist der Gerätename schon vergeben, nimmt die Uhr <name>-2, <name>-3 … bis -9.
// Ablauf in einer eigenen Task (Abfragen dauern je bis 1,5 s, das UI läuft weiter):
//   1. mDNS unter einem sicher freien Hilfsnamen (<name>-<MAC>) starten, damit Abfragen gehen
//   2. <name>, <name>-2 … abfragen; frei ist ein Name, auf den niemand (oder die Uhr selbst) antwortet
//   3. mDNS unter dem freien Namen neu starten, Name in s_mdnsName (Status, Protokoll)
static char          s_mdnsName[40] = "";    // tatsächlich verwendeter Name ohne .local ("" = noch keiner)
static volatile bool s_mdnsBusy     = false; // Task läuft
static volatile bool s_mdnsAgain    = false; // Gerätename während der Suche geändert → noch einmal

static void mdnsTask(void *)
{
  do {
    s_mdnsAgain = false;
    char base[33];
    strlcpy(base, s_host, sizeof(base));
    uint8_t mac[6];
    WiFi.macAddress(mac);
    char name[40];
    snprintf(name, sizeof(name), "%s-%02x%02x%02x", base, mac[3], mac[4], mac[5]);
    MDNS.end();
    if (MDNS.begin(name)) {
      const IPAddress me = WiFi.localIP();
      bool found = false;
      for (int n = 1; n <= 9 && !found; n++) {
        char cand[40];
        if (n == 1) strlcpy(cand, base, sizeof(cand));
        else        snprintf(cand, sizeof(cand), "%s-%d", base, n);
        const IPAddress ip = MDNS.queryHost(cand, 1500);
        if (ip == IPAddress() || ip == me) { strlcpy(name, cand, sizeof(name)); found = true; }
        else logMsg(tr("[Web] Name \"%s\" ist im Netz schon vergeben (%s)", "[Web] name \"%s\" is already taken on the network (%s)"),
                    cand, ip.toString().c_str());
      }
      MDNS.end();                                        // nichts frei: Hilfsname mit MAC bleibt
      if (MDNS.begin(name)) {
        MDNS.addService("http", "tcp", 80);
        strlcpy(s_mdnsName, name, sizeof(s_mdnsName));
        logMsg(tr("[Web] erreichbar unter http://%s.local und http://%s", "[Web] reachable at http://%s.local and http://%s"),
               name, me.toString().c_str());
      }
    }
  } while (s_mdnsAgain && WiFi.status() == WL_CONNECTED);
  s_mdnsBusy = false;
  vTaskDelete(nullptr);
}

static void mdnsStart()
{
  if (WiFi.status() != WL_CONNECTED) return;
  if (s_mdnsBusy) { s_mdnsAgain = true; return; }
  s_mdnsBusy = true;
  if (xTaskCreatePinnedToCore(mdnsTask, "mdns", 4096, nullptr, 1, nullptr, 0) != pdPASS) s_mdnsBusy = false;
}

// WLAN-Stromsparen nur im Messbetrieb (Profil DIGITAL mit fester Bildrate): Ein ständig
// empfangendes Funkteil zieht unregelmäßig Strom, die Versorgung der DACs schwankt dann um
// einige 10 mV – an einem Messgerät verschwimmen eng stehende Striche (III, IV). Mit
// Modem-Stromsparen ist das Funkteil meist aus. Sonst bleibt es aus (stabilere Verbindung).
// Läuft im uiTask einmal pro Sekunde.
static void wifiPowerUpdate()
{
  static int8_t applied = -1;                          // -1 = noch nicht gesetzt (Start: aus)
  const bool save = g_scopeProfile == 1 && g_fixedFps;
  if (applied == (int8_t)save) return;
  if (applied < 0 && !save) { applied = 0; return; }   // Startzustand aus wifiStart()
  WiFi.setSleep(save);
  applied = save;
  if (save) logMsg("%s", tr("[WiFi] Stromsparen an (Messbetrieb: DIGITAL mit fester Bildrate)", "[WiFi] power saving on (measuring mode: DIGITAL with fixed frame rate)"));
  else      logMsg("%s", tr("[WiFi] Stromsparen aus (normaler Betrieb)", "[WiFi] power saving off (normal operation)"));
}

// Schreibt Statusänderungen ins Log (aufgerufen 1× pro Sekunde):
//  - WLAN verbunden (mit SSID, IP, Signal) / Verbindung verloren
//  - beim ersten Verbinden: mDNS mit freiem Namen starten (mdnsStart)
//  - jede NTP-Synchronisierung mit Datum und Uhrzeit
//  - einmalige Warnung, wenn der letzte Sync länger als 2 Intervalle her ist
static void wifiLogChanges()
{
  static wl_status_t last = WL_IDLE_STATUS;
  static time_t lastLoggedSync = 0;
  static bool   overdueLogged  = false;
  static bool   mdnsStarted    = false;

  wl_status_t st = WiFi.status();
  if (st != last) {
    if (st == WL_CONNECTED) {
      logMsg(tr("[WiFi] verbunden mit \"%s\", IP %s, RSSI %d dBm", "[WiFi] connected to \"%s\", IP %s, RSSI %d dBm"),
             WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
      if (!mdnsStarted) { mdnsStarted = true; mdnsStart(); }
    } else if (last == WL_CONNECTED) {
      const uint8_t r = s_discReason;
      logMsg(tr("[WiFi] Verbindung verloren (Grund %u: %s) – versuche erneut", "[WiFi] connection lost (reason %u: %s) – retrying"),
             (unsigned)r, WiFi.disconnectReasonName((wifi_err_reason_t)r));
    }
    last = st;
  }

  // Neuer Sync erkannt = Zeitstempel hat sich seit der letzten Ausgabe geändert
  const time_t syncEpoch = lastSyncEpoch();
  if (g_ntpSynced && syncEpoch != lastLoggedSync) {
    if (s_dstForced >= 0) applyDstOverride(-1);         // Zeitserver da: wieder automatische Sommerzeit
    struct tm st;
    localtime_r(&syncEpoch, &st);
    logMsg("[NTP] Sync %02d.%02d.%04d %02d:%02d:%02d",
           st.tm_mday, st.tm_mon + 1, st.tm_year + 1900, st.tm_hour, st.tm_min, st.tm_sec);
    if (s_rtcEnabled && !rtcSetFromSystem()) logMsg("%s", tr("[RTC] Nachstellen fehlgeschlagen", "[RTC] update failed"));
    lastLoggedSync = syncEpoch;
    overdueLogged  = false;
  }

  // Überfällig? (z.B. WLAN dauerhaft weg oder NTP-Server nicht erreichbar)
  if (!overdueLogged && ntpOverdue()) {
    logMsg(tr("[NTP] Warnung: letzter Sync liegt mehr als 2 Intervalle zurueck", "[NTP] warning: last sync is more than 2 intervals ago"));
    overdueLogged = true;
  }
}
