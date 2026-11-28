// =============================================================================
// ESP32 Oscilloscope Clock v2.0 – uiTask (Kern 0), setup() und loop()
// Teil des Sketches: Die Arduino-IDE hängt alle .ino-Dateien des Ordners in
// alphabetischer Reihenfolge an die Hauptdatei an (ein gemeinsames Programm).
// Deshalb die Buchstaben am Anfang der Dateinamen – sie legen die Reihenfolge fest.
// =============================================================================

//*****************************************************************************
// uiTask – Core 0: Zeitübergabe, OLED, Konsolen-Log
//*****************************************************************************
// Einfacher Zeitplan ohne weitere Tasks:
//   alle  10 ms  publishTime()    → Sekundenzeiger springt max. 10 ms zu spät
//                buttonPoll()     → BOOT-Taster (Profil, Werkseinstellungen)
//                webLoop()        → Webinterface, DNS im Setup-WLAN
//   alle 200 ms  oledUpdate()     → Sekundenanzeige auf dem OLED flüssig
//   alle   1 s   Bildrate, CPU-Last Core 0
//                wifiLogChanges() → Statusmeldungen ins Log
//                webApManage()    → Setup-WLAN ein/aus
// Bildverschiebung gegen Einbrennen: alle SCOPE_SHIFT_EVERY_S Sekunden die
// nächste von neun Lagen (Mitte und acht Punkte auf einem Kreis mit 2 Stufen).
static void scopeShiftUpdate()
{
  static const int8_t POS[9][2] = { {0,0}, {2,0}, {1,1}, {0,2}, {-1,1}, {-2,0}, {-1,-1}, {0,-2}, {1,-1} };
  const int i = s_scopeShift ? (int)((millis() / 1000UL / SCOPE_SHIFT_EVERY_S) % 9) : 0;
  g_shiftX = POS[i][0];
  g_shiftY = POS[i][1];
}

// Zifferblatt automatisch wechseln (s_dialAutoMin > 0): alle n Minuten das
// nächste Zifferblatt. Das gezeigte Zifferblatt wird jedes Mal gespeichert, so
// geht der Wechsel nach dem Einschalten beim zuletzt gezeigten weiter. (Höchstens
// ein kleiner NVS-Eintrag pro Minute – der NVS verteilt die Schreibvorgänge über
// mehrere Flash-Seiten, das hält bei Dauerbetrieb viele Jahrzehnte.)
// Wischen in der Vorschau bleibt jederzeit möglich.
static void dialAutoUpdate()
{
  static uint32_t last = 0;
  const uint32_t now = millis();
  if (!s_dialAutoMin) { last = now; return; }
  if (now - last < (uint32_t)s_dialAutoMin * 60000UL) return;
  last = now;
  g_dialQuiet = true;                      // vor dem Wechsel setzen: der scopeTask liest es beim neuen Zifferblatt
  g_dialStyle = (uint8_t)((g_dialStyle + 1) % DIAL_STYLES);
  saveSetting("dial", g_dialStyle);
}

// Darf das OLED jetzt aufgefrischt werden? Bei fester Bildrate (Profil DIGITAL) nur in der
// Bildpause mit genügend Restzeit; nach OLED_PAUSE_WAIT_MS Verspätung in jedem Fall.
static bool oledSlotFree(uint32_t sinceLastMs)
{
  if (!(g_fixedFps && g_scopeProfile == 1)) return true;
  if (sinceLastMs >= OLED_REFRESH_MS + OLED_PAUSE_WAIT_MS) return true;
  const uint32_t until = g_pauseUntilUs;
  return until && (int32_t)(until - micros()) >= OLED_PAUSE_MIN_US;
}

static void uiTask(void *)
{
  // WICHTIG: OLED (SPI) und WLAN werden HIER initialisiert, nicht in setup():
  // ihre Interrupts landen damit auf Core 0 und stören den Zeichenpfad nicht.
  logMsg(tr("[UI] laeuft auf Core %d", "[UI] running on core %d"), xPortGetCoreID());
  oledInit();
  if (s_rtcEnabled) rtcApply(true);         // Echtzeituhr: Zeit holen, bevor WLAN/NTP starten (I²C-Interrupts auf Core 0)
  wifiStart();
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);    // DevKitC hat zusätzlich einen externen Pull-up

  uint32_t lastOled = 0, lastLog = 0;
  for (;;) {
    publishTime();
    buttonPoll();
    scopeMsgUpdate();
    if (s_bootTest && millis() >= (uint32_t)BOOT_TEST_S * 1000UL) {   // Start-Testbild beenden
      s_bootTest = false; g_testPattern = false;
      logMsg("%s", tr("[Scope] Start-Testbild beendet, Uhr laeuft", "[Scope] start-up test pattern finished, clock running"));
    }
    webLoop();

    const uint32_t now = millis();
    const bool oledDue = now - lastOled >= OLED_REFRESH_MS;
    const bool oledWait = oledDue && !oledSlotFree(now - lastOled);   // wartet auf die Bildpause
    if (oledDue && !oledWait) {
      lastOled = now;
      oledUpdate();                       // ~1 ms SPI-Transfer, nur Core 0
    }
    if (now - lastLog >= 1000) {
      // Bildrate aus dem Bildzähler des scopeTask
      static uint32_t lastFrames = 0;
      const uint32_t f = g_frameCount;
      s_fps = (f - lastFrames) * 1000UL / (now - lastLog);
      // Wächter für die Bildausgabe: Auf Kern 1 ist der Watchdog bewusst aus (siehe scopeTask).
      // Steht der Bildzähler 10 s lang still, hängt die Bildausgabe – dann neu starten und
      // den Grund über den Neustart hinweg merken (RTC-Speicher, nach dem Start im Protokoll).
      static uint8_t stall = 0;
      if (f == lastFrames) {
        if (++stall >= 10) {
          logMsg("%s", tr("[Scope] Bildausgabe steht seit 10 s – Neustart", "[Scope] picture output stalled for 10 s – restarting"));
          s_stallMagic = STALL_MAGIC;
          delay(200);                                 // Meldung noch seriell ausgeben
          ESP.restart();
        }
      } else stall = 0;
      // CPU-Last Core 0 aus der Leerlaufzeit der letzten Sekunde
      const uint32_t idle = s_idleUs;
      s_idleUs = 0;
      const uint32_t spanUs = (now - lastLog) * 1000UL;
      s_cpu0Load = idle >= spanUs ? 0 : (uint8_t)(100UL - idle * 100UL / spanUs);
      lastFrames = f;
      lastLog = now;
      wifiLogChanges();
      webApManage();
      scopeShiftUpdate();
      dialAutoUpdate();
      // Ohne NTP: Systemuhr alle 10 min aus der genaueren RTC nachstellen
      static uint32_t lastRtc = 0;
      if (s_rtcEnabled && !g_ntpSynced && now - lastRtc >= 600000UL) { lastRtc = now; rtcToSystem(); }
    }
    vTaskDelay(pdMS_TO_TICKS(oledWait ? 2 : 10));   // Rechenzeit abgeben; beim Warten auf die Bildpause öfter nachsehen
  }
}

//*****************************************************************************
// setup / loop
//*****************************************************************************
// setup() läuft im Arduino-loopTask (Core 1). Es startet nur die beiden
// Haupttasks und überlässt ihnen dann die Arbeit.
void setup()
{
  Serial.begin(SERIAL_BAUD);
  delay(200);                             // USB-Seriell kurz Zeit geben
  Serial.println();
  // Gespeicherte Einstellungen laden (Profil, Zifferblatt, Strahl, Zeit, OLED, Sprache) –
  // vor der ersten Ausgabe (wegen der Sprache) und vor dem Start der Tasks
  loadSettings();
  zblankApply(g_zblank, g_zblankHigh);      // Z-Ausgang wie gespeichert (aus = Pin hochohmig)
  if (BOOT_TEST_S > 0) logMsg(tr("[Scope] Testbild fuer %d s", "[Scope] test pattern for %d s"), (int)BOOT_TEST_S);
  logMsg(tr("ESP32 Oscilloscope Clock v" FW_VERSION " (Idee nach Mauro Pintus 2018)", "ESP32 Oscilloscope Clock v" FW_VERSION " (idea by Mauro Pintus 2018)"));
  logMsg("CPU: %lu MHz \xC2\xB7 \xC2\xA9 Christian Holz", (unsigned long)getCpuFrequencyMhz());   // · und © in UTF-8

  // Bis zum ersten publishTime() die Startzeit anzeigen
  g_timePacked = packTime(FALLBACK_H, FALLBACK_M, FALLBACK_S);

  logMsg(tr("[Scope] Profil: %s – BOOT-Taster %u s halten zum Umschalten", "[Scope] profile: %s – hold BOOT button %u s to switch"),
                profileName(g_scopeProfile), (unsigned)(BUTTON_LONG_MS / 1000));

  //                      Funktion   Name     Stack  Param    Prio Handle           Kern
  logMsg(tr("Letzter Neustart: %s", "Last restart: %s"), resetReasonText());
  if (s_stallMagic == STALL_MAGIC)
    logMsg("%s", tr("[Scope] vorheriger Neustart: Bildausgabe stand still (Waechter)", "[Scope] previous restart: picture output had stalled (watchdog)"));
  s_stallMagic = 0;
  esp_register_freertos_idle_hook_for_cpu(idleHookCore0, 0);   // CPU-Last-Messung Core 0

  xTaskCreatePinnedToCore(uiTask,    "ui",    8192, nullptr, 1,   &uiTaskHandle,    UI_CORE);
  xTaskCreatePinnedToCore(scopeTask, "scope", 4096, nullptr, 1,   &scopeTaskHandle, SCOPE_CORE);
}

// Die Arduino-loop() wird nicht gebraucht: Core 1 gehört dem scopeTask.
// Der loopTask legt sich beim ersten Durchlauf dauerhaft schlafen.
void loop()
{
  vTaskSuspend(nullptr);
}
