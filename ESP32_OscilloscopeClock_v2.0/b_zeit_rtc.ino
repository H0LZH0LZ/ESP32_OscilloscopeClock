// =============================================================================
// ESP32 Oscilloscope Clock v2.0 – Uhrzeit (NTP, von Hand) und optionale Echtzeituhr DS3231
// Teil des Sketches: Die Arduino-IDE hängt alle .ino-Dateien des Ordners in
// alphabetischer Reihenfolge an die Hauptdatei an (ein gemeinsames Programm).
// Deshalb die Buchstaben am Anfang der Dateinamen – sie legen die Reihenfolge fest.
// =============================================================================

//*****************************************************************************
// Zeit (Core 0)
//*****************************************************************************

// Wird vom SNTP-Client nach JEDER erfolgreichen Synchronisierung aufgerufen
// (erste nach dem Verbinden, danach alle NTP_SYNC_INTERVAL_MS). Läuft im
// lwIP-Task – daher hier nur Zustand merken, Ausgabe macht wifiLogChanges().
static void onNtpSync(struct timeval *tv)
{
  const time_t e = tv ? tv->tv_sec : time(nullptr);
  portENTER_CRITICAL(&g_syncMux);
  g_lastSyncEpoch = e;
  portEXIT_CRITICAL(&g_syncMux);
  g_ntpSynced = true;
}

// Liefert die aktuelle lokale Zeit (Zeitzone/Sommerzeit aus TZ_INFO).
// Rückgabe true  = echte Zeit nach NTP-Sync oder von Hand gestellt (inkl. Datum),
//         false = weder noch: Zeit läuft ab FALLBACK_H:M:S seit Einschalten,
//                 Datumsfelder sind 0 und dürfen nicht angezeigt werden.
// Danach läuft die Systemuhr des ESP32 selbstständig weiter, auch wenn das
// WLAN später wegfällt. Eine von Hand gestellte Zeit geht beim Neustart
// verloren (der ESP32 hat keine gepufferte Echtzeituhr).
static bool currentTime(struct tm &out)
{
  if (timeValid()) {
    time_t now = time(nullptr);
    localtime_r(&now, &out);
    return true;
  }
  static const uint32_t base = FALLBACK_H * 3600UL + FALLBACK_M * 60UL + FALLBACK_S;
  uint32_t sec = base + millis() / 1000UL;
  memset(&out, 0, sizeof(out));
  out.tm_hour = (sec / 3600UL) % 24;
  out.tm_min  = (sec / 60UL) % 60;
  out.tm_sec  =  sec % 60;
  out.tm_wday = -1;                         // Markierung: Datum unbekannt
  return false;
}

// Berechnet die aktuelle Zeit und übergibt sie an den scopeTask (Core 1).
static void publishTime()
{
  struct tm t;
  currentTime(t);
  g_timePacked = packTime(t.tm_hour, t.tm_min, t.tm_sec);
}

//*****************************************************************************
// Echtzeituhr DS3231 (optional, Core 0)
//*****************************************************************************
// Ein DS3231-Modul (z.B. ZS-042) an I²C (SDA = RTC_SDA_PIN, SCL = RTC_SCL_PIN, 3V3, GND)
// hält Datum und Uhrzeit mit seiner Knopfzelle auch ohne Strom und ohne Internet
// (±2 ppm ≈ 1 Minute pro Jahr). Im Webinterface ein-/ausschaltbar (Standard: aus).
//   Start:      gültige RTC-Zeit → Systemuhr stellen (g_timeRtc), bis NTP kommt
//   NTP-Sync:   RTC nachstellen (jede Stunde, siehe wifiLogChanges)
//   Von Hand:   gestellte Zeit auch in die RTC schreiben
//   ohne NTP:   alle 10 min die Systemuhr aus der RTC nachstellen (genauer als der ESP32)
// Die RTC läuft in UTC – Zeitzone und Sommerzeit rechnet weiterhin der ESP32.
// Alle Zugriffe laufen im uiTask (auch die Webserver-Handler), also ohne Sperren.
static const uint8_t RTC_ADDR = 0x68;
static bool    s_rtcEnabled = RTC_ENABLE;   // Einstellung (NVS "rtc")
static bool    s_rtcFound   = false;        // DS3231 antwortet
static bool    s_rtcValid   = false;        // RTC-Zeit gültig (Oszillator lief durch, Jahr plausibel)
static bool    s_wireOn     = false;

static uint8_t bcd2bin(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static uint8_t bin2bcd(int v)     { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

// Tage seit 1970-01-01 für ein Datum (gregorianisch) – ohne timegm(), das newlib nicht hat
static int64_t daysFromCivil(int y, int m, int d)
{
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const int yoe = y - era * 400;
  const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

static bool rtcRead(uint8_t reg, uint8_t *buf, size_t n)
{
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)RTC_ADDR, (int)n) != (int)n) return false;
  for (size_t i = 0; i < n; i++) buf[i] = Wire.read();
  return true;
}

static bool rtcWrite(uint8_t reg, const uint8_t *buf, size_t n)
{
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(reg);
  Wire.write(buf, n);
  return Wire.endTransmission() == 0;
}

// Liest die RTC-Zeit (UTC) als Unix-Zeit. false: keine Antwort, Oszillator war
// gestoppt (Batterie leer/fehlt, OSF-Bit) oder unplausibles Datum.
static bool rtcGet(time_t &out)
{
  uint8_t r[7], st;
  if (!rtcRead(0x00, r, 7) || !rtcRead(0x0F, &st, 1)) { s_rtcFound = false; return false; }
  s_rtcFound = true;
  if (st & 0x80) { s_rtcValid = false; return false; }               // OSF: Zeit nicht verlässlich
  const int sec = bcd2bin(r[0] & 0x7F), min = bcd2bin(r[1] & 0x7F);
  const int hour = (r[2] & 0x40) ? (bcd2bin(r[2] & 0x1F) % 12 + ((r[2] & 0x20) ? 12 : 0))   // 12-h-Modus
                                 : bcd2bin(r[2] & 0x3F);
  const int day = bcd2bin(r[4] & 0x3F), mon = bcd2bin(r[5] & 0x1F), year = 2000 + bcd2bin(r[6]);
  if (year < 2024 || mon < 1 || mon > 12 || day < 1 || day > 31 || hour > 23 || min > 59 || sec > 59) { s_rtcValid = false; return false; }
  out = (time_t)(daysFromCivil(year, mon, day) * 86400LL + hour * 3600 + min * 60 + sec);
  s_rtcValid = true;
  return true;
}

// Schreibt die aktuelle Systemzeit (UTC) in die RTC und löscht das OSF-Bit.
static bool rtcSetFromSystem()
{
  if (!s_wireOn) return false;
  const time_t now = time(nullptr);
  struct tm u;
  gmtime_r(&now, &u);
  const uint8_t r[7] = { bin2bcd(u.tm_sec), bin2bcd(u.tm_min), bin2bcd(u.tm_hour),   // 24-h-Modus
                         (uint8_t)(u.tm_wday + 1), bin2bcd(u.tm_mday), bin2bcd(u.tm_mon + 1),
                         bin2bcd((u.tm_year + 1900) % 100) };
  uint8_t ctl = 0, st = 0;
  bool ok = rtcWrite(0x00, r, 7);
  if (ok && rtcRead(0x0E, &ctl, 1) && (ctl & 0x80)) { ctl &= 0x7F; rtcWrite(0x0E, &ctl, 1); }   // EOSC aus → läuft auch auf Batterie
  if (ok && rtcRead(0x0F, &st, 1)) { st &= 0x7F; ok = rtcWrite(0x0F, &st, 1); }                  // OSF löschen
  s_rtcFound = ok;
  if (ok) s_rtcValid = true;
  return ok;
}

// Systemuhr aus der RTC stellen (nur solange kein NTP da ist). Liefert true bei Erfolg.
static bool rtcToSystem()
{
  time_t e;
  if (!s_wireOn || g_ntpSynced || !rtcGet(e)) return false;
  struct timeval tv = { e, 0 };
  settimeofday(&tv, nullptr);
  g_timeRtc = true;
  return true;
}

// RTC ein- oder ausschalten (Start und Webinterface). Beim Einschalten: Ist die
// Systemzeit schon gültig (NTP oder von Hand), wird sie in die RTC geschrieben,
// sonst wird die Systemzeit aus der RTC gestellt.
static void rtcApply(bool on)
{
  s_rtcEnabled = on;
  if (!on) {
    if (s_wireOn) { Wire.end(); s_wireOn = false; }
    s_rtcFound = s_rtcValid = false;
    return;
  }
  if (!s_wireOn) { s_wireOn = Wire.begin(RTC_SDA_PIN, RTC_SCL_PIN, 100000); Wire.setTimeOut(20); }
  time_t e;
  if (g_ntpSynced || g_timeManual) {
    if (rtcSetFromSystem()) logMsg("%s", tr("[RTC] DS3231 gefunden, Uhrzeit uebertragen", "[RTC] DS3231 found, time transferred"));
  } else if (rtcToSystem()) {
    e = time(nullptr); struct tm lt; localtime_r(&e, &lt);
    logMsg(tr("[RTC] Uhrzeit aus der RTC: %02d.%02d.%04d %02d:%02d:%02d", "[RTC] time from RTC: %02d.%02d.%04d %02d:%02d:%02d"),
           lt.tm_mday, lt.tm_mon + 1, lt.tm_year + 1900, lt.tm_hour, lt.tm_min, lt.tm_sec);
  }
  if (!s_rtcFound)
    logMsg(tr("[RTC] kein DS3231 gefunden (SDA GPIO%d, SCL GPIO%d)", "[RTC] no DS3231 found (SDA GPIO%d, SCL GPIO%d)"), RTC_SDA_PIN, RTC_SCL_PIN);
  else if (!s_rtcValid)
    logMsg("%s", tr("[RTC] Zeit ungueltig (Batterie leer oder neu) – wird beim naechsten NTP-Abgleich oder von Hand gestellt",
                    "[RTC] time invalid (battery empty or new) – set at the next NTP sync or by hand"));
}
