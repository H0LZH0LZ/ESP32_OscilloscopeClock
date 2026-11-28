// =============================================================================
// ESP32 Oscilloscope Clock v2.0 – Bildausgabe (Kern 1): Vektor-Engine, Linienzüge, Zifferblätter, Rundtour, Flimmerschutz, scopeTask
// Teil des Sketches: Die Arduino-IDE hängt alle .ino-Dateien des Ordners in
// alphabetischer Reihenfolge an die Hauptdatei an (ein gemeinsames Programm).
// Deshalb die Buchstaben am Anfang der Dateinamen – sie legen die Reihenfolge fest.
// =============================================================================

//*****************************************************************************
// Vektor-Engine (Core 1)
//*****************************************************************************
// Ziel: ALLE Linien und Punkte gleich hell – auch auf älteren Röhren-Oszilloskopen.
//
// Die Helligkeit einer Spur auf dem Schirm hängt davon ab, wie lange der
// Strahl auf jedem Stück Weg verweilt (Energie pro Länge). Gleich hell heißt
// also: überall dieselbe Verweilzeit pro Längeneinheit. Daraus folgen die Regeln:
//
//  1. Gleiche Abstände: Jede Linie wird in Schritte von genau 1 DAC-Einheit
//     Länge zerlegt – gemessen entlang der Linie (euklidisch). Bresenham im
//     Original setzt bei 45° nur 0,71 Punkte pro Einheit; schräge Linien waren
//     dort bis zu ~20 % dunkler als waagerechte.
//  2. Gleiche Verweilzeit: Jeder Schreibschritt dauert genau BEAM_NS_PER_UNIT.
//     Jeder Schritt hat dazu einen festen Zieltermin auf dem CPU-Taktzähler;
//     verzögert ein Interrupt einen Schritt, werden die folgenden kürzer.
//  3. Kein Verweilen an Ecken: Der Endpunkt einer Linie ist der Startpunkt
//     der nächsten und wird nur EINMAL ausgegeben (Original: doppelt → helle
//     Punkte an jeder Ecke).
//  4. Rundungsrest: Kurze Linien (in den Ziffern oft nur 1–2 Einheiten) werden
//     nicht einzeln gerundet; der Rest wandert in die nächste Linie. Ein ganzer
//     Linienzug bekommt so exakt seine Länge an Verweilzeit.
//  5. Sprünge zwischen Linienzügen (Rücklauf): Ohne Dunkeltastung bleibt
//     auf dem Schirm eine Spur. Sie wird so schwach wie möglich gehalten:
//      a) Sprünge laufen in 1-Einheit-Schritten mit JUMP_SPEED-facher
//         Geschwindigkeit (Spur = 1/JUMP_SPEED der Linienhelligkeit) und
//         bremsen auf den letzten JUMP_RAMP Einheiten auf JUMP_LANDING ab.
//         So kommen auch langsame X/Y-Verstärker alter Oszilloskope präzise am
//         Ziel an (ein harter Sprung würde dort über- oder nachschwingen).
//      b) Zifferblatt und Ziffern werden beim Start einmal zu einer
//         Rundtour mit möglichst kurzen Sprüngen sortiert (buildTour).
//      c) Der Sekundenzeiger wird hin (Mitte → Spitze) und zurück je
//         mit halber Helligkeit gezeichnet. Der lange Sprung vom Rand zurück
//         zur Mitte entfällt damit ganz – der Strahl "läuft" auf dem Zeiger.
//      d) Jeder Linienzug wird von dem Ende aus gezeichnet, das näher am
//         Strahl liegt.
//     Optional (Webinterface, Kabel an ZBLANK_PIN): Dunkeltastung über den
//     Z-Eingang des Oszilloskops – der Strahl ist während des Sprungs aus, die
//     Spur verschwindet ganz.
//     JUMP_SPEED 0 = harter Sprung wie im Original.
//  6. Begrenzte Geschwindigkeit: 1 DAC-Einheit (≈ 12,5 mV) pro 3 µs beim
//     Schreiben ist für jede Röhre langsam genug.
//
// Alle Funktionen hier tragen IRAM_ATTR und die Tabellen liegen im RAM:
// So gibt es keine Flash-Cache-Fehlzugriffe (Nachladen aus dem Flash dauert
// unterschiedlich lange), die das Timing und damit die Helligkeit stören.

// Aktuell ausgegebene DAC-Werte (= Strahlposition)
static int lastx = -1, lasty = -1;

// Zeitsteuerung in CPU-Takten
static uint32_t s_stepCycles = 0;   // Verweilzeit eines Schreibschritts (BEAM_NS_PER_UNIT)
// Verweilzeit eines Sprungschritts abhängig vom Restweg r (0 … JUMP_RAMP):
// r = JUMP_RAMP und mehr → volle Sprunggeschwindigkeit, r = 0 → JUMP_LANDING
static uint32_t s_jumpCycles[JUMP_RAMP + 1];
static uint32_t s_settleCycles = 0; // Einschwingzeit bei Dunkeltastung
static uint32_t s_jumpSettleCycles = 0; // Verweilen am Sprungziel im Profil DIGITAL (g_jumpSettleNs)
static uint32_t s_frameCycles = 0;  // Bilddauer bei fester Bildrate (1/FIXED_FPS)
static uint32_t s_frameStart  = 0;  // Beginn des laufenden Bildes
static uint32_t s_cpuMhz      = 240; // CPU-Takt (für µs aus Takten)
static uint32_t s_deadline   = 0;   // Zieltermin des aktuellen Schritts

// Bildverschiebung gegen Einbrennen: Versatz des laufenden Bildes in DAC-Stufen
// (nur Core 1, einmal pro Bild aus g_shiftX/Y übernommen). Er wird erst beim
// Schreiben auf die DACs addiert – die gesamte Zeichenlogik (lastx/lasty,
// Sprünge, Rundtour) rechnet weiter in den Koordinaten der Vektordaten.
// Höchstens ±2 Stufen; die Vektordaten nutzen 3…253, es wird also nie etwas
// abgeschnitten. Das Begrenzen auf 0…255 ist nur eine Sicherung.
static int s_ox = 0, s_oy = 0;
static inline uint8_t IRAM_ATTR shifted(int v, int o) {
  v += o;
  return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

// Schreibt einen 8-Bit-Wert auf den X-DAC (GPIO25).
// USE_FAST_DAC: direkter Registerzugriff, nur wenige CPU-Takte.
// Sonst: Arduino-dacWrite(), deutlich langsamer (Treiberaufruf).
static inline void IRAM_ATTR dacOutX(uint8_t v) {
  v = shifted(v, s_ox);
#if USE_FAST_DAC
  SET_PERI_REG_BITS(RTC_IO_PAD_DAC1_REG, RTC_IO_PDAC1_DAC, v, RTC_IO_PDAC1_DAC_S);
#else
  dacWrite(DAC_X_PIN, v);
#endif
}

// Schreibt einen 8-Bit-Wert auf den Y-DAC (GPIO26).
static inline void IRAM_ATTR dacOutY(uint8_t v) {
  v = shifted(v, s_oy);
#if USE_FAST_DAC
  SET_PERI_REG_BITS(RTC_IO_PAD_DAC2_REG, RTC_IO_PDAC2_DAC, v, RTC_IO_PDAC2_DAC_S);
#else
  dacWrite(DAC_Y_PIN, v);
#endif
}

// Berechnet die Schrittdauern aus Strahlgeschwindigkeit (ns pro Schritt) und
// Rücklauf-Tempo. Läuft auf Core 1: beim Start und zwischen zwei Bildern, wenn
// die Werte im Webinterface geändert wurden.
static void beamTiming(uint16_t beamNs, uint8_t jumpSpeed)
{
  s_stepCycles = (uint32_t)((uint64_t)beamNs * getCpuFrequencyMhz() / 1000ULL);
  if (s_stepCycles < 1) s_stepCycles = 1;
  // Sprung-Bremsrampe vorberechnen (spart Divisionen im Zeichenpfad).
  // Ist das Tempo kleiner als JUMP_LANDING, wird gleichmäßig mit diesem Tempo gefahren.
  static_assert(JUMP_LANDING >= 1 && JUMP_RAMP >= 1, "config.h: JUMP_LANDING >= 1 und JUMP_RAMP >= 1");
  if (jumpSpeed == 0) return;                          // harter Sprung: keine Rampe nötig
  const uint32_t land = jumpSpeed < JUMP_LANDING ? jumpSpeed : JUMP_LANDING;
  for (int r = 0; r <= JUMP_RAMP; r++) {
    const uint32_t v16 = 16 * land + 16 * (jumpSpeed - land) * r / JUMP_RAMP;
    s_jumpCycles[r] = v16 ? (s_stepCycles * 16) / v16 : s_stepCycles;
    if (s_jumpCycles[r] < 1) s_jumpCycles[r] = 1;
  }
}

// Schaltet beide DACs ein und berechnet die Schrittdauern. dacWrite()
// übernimmt die komplette Pad-Konfiguration (Power-up, Kosinusgenerator aus)
// für ESP-IDF 4 und 5; danach schreiben dacOutX/Y nur noch ins Register.
static void dacInit() {
  dacWrite(DAC_X_PIN, 0x80);
  dacWrite(DAC_Y_PIN, 0x80);
  lastx = lasty = 0x80;
  beamTiming(g_beamNs, g_jumpSpeed);
  s_settleCycles = (uint32_t)((uint64_t)ZBLANK_SETTLE_NS * getCpuFrequencyMhz() / 1000ULL);
  s_jumpSettleCycles = (uint32_t)((uint64_t)g_jumpSettleNs * getCpuFrequencyMhz() / 1000ULL);
  static_assert(FIXED_FPS >= 10 && FIXED_FPS <= 1000, "config.h: FIXED_FPS 10 bis 1000");
  s_cpuMhz = getCpuFrequencyMhz();
  s_frameCycles = s_cpuMhz * 1000000UL / FIXED_FPS;
  s_deadline = s_frameStart = ESP.getCycleCount();
}

// Gibt einen Strahlpunkt aus und hält ihn 'cycles' CPU-Takte lang.
// Die DACs werden nur bei Änderung beschrieben; X und Y unmittelbar
// nacheinander, damit kein sichtbarer Zwischenpunkt entsteht.
static inline void IRAM_ATTR beamPoint(int x, int y, uint32_t cycles)
{
  if (x != lastx) { lastx = x; dacOutX((uint8_t)x); }
  if (y != lasty) { lasty = y; dacOutY((uint8_t)y); }
#if defined EXCEL
  (void)cycles;
  Serial.printf("0x%02X,0x%02X,\n", x & 0xFF, y & 0xFF);
#else
  s_deadline += cycles;
  // Mehr als 64 Schreibschritte im Verzug (z.B. Core 1 wurde für einen
  // Flash-Zugriff kurz angehalten)? Dann nicht "nachholen" – sonst würde eine
  // Strecke im Zeitraffer und damit zu dunkel gezeichnet. Zeitplan neu setzen.
  if ((int32_t)(ESP.getCycleCount() - s_deadline) > (int32_t)(64 * s_stepCycles))
    s_deadline = ESP.getCycleCount();
  while ((int32_t)(ESP.getCycleCount() - s_deadline) < 0) { }
#endif
}

// Ganzzahlige Quadratwurzel (für Längen; ohne Gleitkomma und ohne libm aus
// dem Flash, damit der Zeichenpfad vollständig im IRAM bleibt).
static inline uint32_t IRAM_ATTR isqrt32(uint32_t v)
{
  uint32_t r = 0, bit = 1UL << 30;
  while (bit > v) bit >>= 2;
  while (bit) {
    if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
    else              { r >>= 1; }
    bit >>= 2;
  }
  return r;
}

// Fährt den Strahl von (x1,y1) nach (x2,y2) in Schritten von 1 DAC-Einheit
// Länge; jeder Schritt verweilt 'cycles' CPU-Takte.
// Der Startpunkt wird NICHT ausgegeben (er ist der aktuelle Strahlpunkt),
// der Endpunkt schon.
//
// carry16: Rundungsrest in 1/16 Einheiten, der von Linie zu Linie eines
// Linienzugs weitergereicht wird (Regel 4). nullptr = Sprung: mindestens ein
// Schritt, kein Übertrag. Linien kürzer als ½ Einheit können mit Übertrag
// 0 Schritte bekommen – ihr Anteil wandert dann in die nächste Linie.
static void IRAM_ATTR beamMove(int x1, int y1, int x2, int y2, uint32_t cycles, int32_t *carry16)
{
  const int dx = x2 - x1, dy = y2 - y1;
  // Länge in 1/16 Einheiten: sqrt((dx²+dy²)·256) = 16·Länge
  int32_t len16 = (int32_t)isqrt32((uint32_t)(dx * dx + dy * dy) << 8);
  int n;
  if (carry16) {
    len16 += *carry16;
    n = (len16 + 8) / 16;                        // gerundet, kann 0 sein
    if (n < 0) n = 0;
    *carry16 = len16 - n * 16;
    if (n == 0) return;
  } else {
    n = (len16 + 8) / 16;
    if (n < 1) n = 1;
  }
  // Zwischenpunkte in Festkomma 16.16 (+0,5 für korrektes Runden)
  int32_t fx = x1 * 65536 + 0x8000, fy = y1 * 65536 + 0x8000;
  const int32_t ix = dx * 65536 / n, iy = dy * 65536 / n;   // dx, dy dürfen negativ sein
  for (int k = 1; k < n; k++) {
    fx += ix; fy += iy;
    beamPoint(fx >> 16, fy >> 16, cycles);
  }
  beamPoint(x2, y2, cycles);             // exakt auf dem Endpunkt landen
}

// ---- Dunkeltastung über den Z-Eingang (optional, im Webinterface einschaltbar) ----
// Ein drittes Kabel von GPIO ZBLANK_PIN zum Z-Eingang des Oszilloskops schaltet den
// Strahl während der Sprünge aus – die Rücklaufspuren verschwinden ganz.
static_assert(ZBLANK_PIN >= 0 && ZBLANK_PIN < 32 && ZBLANK_PIN != DAC_X_PIN && ZBLANK_PIN != DAC_Y_PIN,
              "config.h: ZBLANK_PIN muss ein freier GPIO 0-31 sein (nicht 25/26)");
// Schaltet den Strahl aus (dark=true) oder wieder an. Direkter Registerzugriff:
// wenige Takte, IRAM-sicher.
static inline void IRAM_ATTR zBlank(bool dark)
{
  if (dark == g_zblankHigh) REG_WRITE(GPIO_OUT_W1TS_REG, 1UL << ZBLANK_PIN);
  else                      REG_WRITE(GPIO_OUT_W1TC_REG, 1UL << ZBLANK_PIN);
}

// Dunkeltastung ein-/ausschalten (Core 0, beim Start und aus dem Webinterface).
// Aus: Pin hochohmig (Eingang) – ohne Kabel am Z-Eingang passiert also nichts.
// An: erst den Pegel "Strahl an" setzen, dann als Ausgang schalten.
static void zblankApply(bool on, bool activeHigh)
{
  g_zblank = false;                                      // Zeichenpfad tastet ab jetzt nicht mehr
  g_zblankHigh = activeHigh;
  if (!on) { pinMode(ZBLANK_PIN, INPUT); return; }
  digitalWrite(ZBLANK_PIN, activeHigh ? LOW : HIGH);     // Strahl an
  pinMode(ZBLANK_PIN, OUTPUT);
  g_zblank = true;
}

// Sprung (Rücklauf) zum Punkt (x2,y2) – siehe Regel 5.
// Die Sprungart hängt vom Oszilloskop-Profil ab (BOOT-Taster, g_scopeProfile):
//   digital → harter Sprung: ein digitales Oszilloskop würde jeden Zwischenpunkt
//             eines gefahrenen Sprungs als hellen Abtastpunkt zeigen. Danach
//             g_jumpSettleNs am Ziel verweilen, bis die Ausgangsstufe steht.
//   analog  → gebremster Sprung (JUMP_SPEED/JUMP_LANDING/JUMP_RAMP).
// Mit Dunkeltastung (g_zblank) wird immer im Dunkeln hart gesprungen.
static void IRAM_ATTR beamJump(int x2, int y2)
{
  if (x2 == lastx && y2 == lasty) return;
  if (g_zblank) {
    // Dunkel tasten, hart springen, im Dunkeln einschwingen lassen, Strahl an.
    zBlank(true);
    beamPoint(x2, y2, s_settleCycles);
    zBlank(false);
    return;
  }
  if (g_scopeProfile == 1) {
    // Harter Sprung, dann kurz am Ziel verweilen
    beamPoint(x2, y2, s_jumpSettleCycles);
    return;
  }
  if (g_jumpSpeed == 0) {
    // Harter Sprung wie im Original (ohne Verweilzeit)
    if (x2 != lastx) { lastx = x2; dacOutX((uint8_t)x2); }
    if (y2 != lasty) { lasty = y2; dacOutY((uint8_t)y2); }
    return;
  }
  // Schnell fahren, auf den letzten JUMP_RAMP Einheiten abbremsen
  const int x1 = lastx, y1 = lasty, dx = x2 - x1, dy = y2 - y1;
  const int32_t len16 = (int32_t)isqrt32((uint32_t)(dx * dx + dy * dy) << 8);
  int n = (len16 + 8) / 16;
  if (n < 1) n = 1;
  int32_t fx = x1 * 65536 + 0x8000, fy = y1 * 65536 + 0x8000;
  const int32_t ix = dx * 65536 / n, iy = dy * 65536 / n;
  for (int k = 1; k < n; k++) {
    fx += ix; fy += iy;
    const int r = n - k;                                 // Restweg in Einheiten
    beamPoint(fx >> 16, fy >> 16, s_jumpCycles[r < JUMP_RAMP ? r : JUMP_RAMP]);
  }
  beamPoint(x2, y2, s_jumpCycles[0]);
}

//*****************************************************************************
// Linienzüge ("Strokes")
//*****************************************************************************
// (Struktur "Stroke" siehe Dateianfang – sie muss dort stehen, weil die
// Arduino-IDE vor dem Kompilieren Funktionsprototypen an den Anfang setzt.)

static inline int strokeX(const Stroke &st, bool end) { return st.t[end ? st.b : st.a]; }
static inline int strokeY(const Stroke &st, bool end) { return st.t[(end ? st.b : st.a) + 1]; }

// Zeichnet einen Stroke: Sprung zum Startpunkt, dort einen normalen Schritt
// verweilen, dann alle Linien mit 'cycles' pro Schritt.
static void IRAM_ATTR drawStroke(const Stroke &st, uint32_t cycles)
{
  const byte *t = st.t;
  const int dir = (st.b >= st.a) ? 2 : -2;
  beamJump(t[st.a], t[st.a + 1]);
  beamPoint(t[st.a], t[st.a + 1], cycles);               // Startpunkt wie jeder andere Punkt
  int32_t carry16 = 0;                                    // Rundungsrest je Linienzug
  for (int k = st.a; k != st.b; k += dir)
    beamMove(t[k], t[k + 1], t[k + dir], t[k + dir + 1], cycles, &carry16);
}

// Sucht ab Byte-Offset i den nächsten Linienzug mit mindestens 2 Punkten.
// Liefert false am Tabellenende. Danach zeigt i hinter den Linienzug.
static bool IRAM_ATTR nextStroke(const byte *table, int size, byte sep, int &i, Stroke &out)
{
  while (i + 1 < size && table[i] != 0xFF) {
    if (table[i] == sep) { i++; continue; }              // (mehrere) Trenner überspringen
    int end = i;                                          // Punkte bei i, i+2, …, end-2
    while (end + 1 < size && table[end] != sep && table[end] != 0xFF) end += 2;
    const int start = i;
    i = end;
    if ((end - start) / 2 >= 2) {                         // Einzelpunkte wie im Original ignorieren
      out.t = table; out.a = start; out.b = end - 2;
      return true;
    }
  }
  return false;
}

//*****************************************************************************
// PlotTable – zeichnet Linienzüge aus einer Tabelle in DataTable.h
//*****************************************************************************
// Tabellenformat (Details in DataTable.h):
//   Punkte (x, y) je 1 Byte; aufeinanderfolgende Punkte = Linie.
//   'sep' (0x00) trennt Linienzüge, 0xFF beendet die Tabelle bzw. bei den
//   Zeigern eine Zeigerstellung.
//
//   table       Tabelle
//   size        Länge in Bytes (sizeof)
//   sep         Trennwert: 0x00 bei Zifferblatt/Ziffern, 0xFF bei Zeigern
//   offset      Start in Bytes; bei Zeigern = Stellung × Eintragslänge
//   brightPct   Helligkeit in Prozent (100 = normal). Verkürzt bzw. verlängert
//               die Verweilzeit pro Schritt – für Motive, deren Linien so dicht
//               nebeneinander liegen, dass sie auf dem Schirm verschmelzen
//               (Stunden-/Minutenzeiger, siehe HAND_BRIGHT_PCT in config.h).
//
// Pro Linienzug: Sprung zum näheren Ende (schwache Rücklaufspur), dort einen
// normalen Schritt verweilen, dann alle Linien – ggf. in umgekehrter
// Reihenfolge (Regel 5d; die Helligkeit ist richtungsunabhängig). Linienzüge
// aus nur einem Punkt werden wie im Original nicht gezeichnet. Die
// Tabellengrenze wird immer geprüft, auch wenn ein Endzeichen fehlt.
static void IRAM_ATTR PlotTable(const byte *table, int size, byte sep, int offset, int brightPct = 100)
{
  const uint32_t cycles = (uint32_t)((uint64_t)s_stepCycles * brightPct / 100);
  int i = offset;
  Stroke st;
  while (nextStroke(table, size, sep, i, st)) {
    // Näheres Ende wählen (quadratischer Abstand reicht zum Vergleich)
    const int ds = (strokeX(st, 0) - lastx) * (strokeX(st, 0) - lastx) + (strokeY(st, 0) - lasty) * (strokeY(st, 0) - lasty);
    const int de = (strokeX(st, 1) - lastx) * (strokeX(st, 1) - lastx) + (strokeY(st, 1) - lasty) * (strokeY(st, 1) - lasty);
    if (de < ds) { const int16_t tmp = st.a; st.a = st.b; st.b = tmp; }
    drawStroke(st, cycles);
  }
}

//*****************************************************************************
// Zifferblätter
//*****************************************************************************
// Liefert die Ziffern-Tabelle zum Zifferblatt-Stil und ihre Größe in Bytes:
//   0 = Ziffern 1–12          1 = nur 12, 3, 6, 9
//   2 = römisch I–XII         3 = nur XII, III, VI, IX
//   4 = Bahnhof: Stundenbalken (DialStation) statt Stundenstrichen und Ziffern
static const int DIAL_STYLES = 5;                         // Anzahl der Zifferblätter

static const uint8_t *dialDigits(int style, int &size)
{
  switch (style) {
    case 1:  size = sizeof(DialDigitsMin);    return DialDigitsMin;
    case 2:  size = sizeof(DialDigitsRoman);  return DialDigitsRoman;
    case 3:  size = sizeof(DialDigitsRoman4); return DialDigitsRoman4;
    case 4:  size = 0;                        return nullptr;   // Bahnhof: keine Ziffern
    default: size = sizeof(DialDigits12);    return DialDigits12;
  }
}

static const char *dialName(int style)
{
  switch (style) {
    case 1:  return "12/3/6/9";
    case 2:  return "I-XII";
    case 3:  return "XII/III/VI/IX";
    case 4:  return tr("Bahnhof", "station");
    default: return "1-12";
  }
}

//*****************************************************************************
// Rundtour für Zifferblatt + Ziffern (beim Start und bei jedem Zifferblatt-
// Wechsel berechnet)
//*****************************************************************************
// Zifferblatt-Striche und Ziffern ändern sich nie. Ihre Reihenfolge und
// Zeichenrichtung werden deshalb einmal so optimiert, dass die Summe aller
// Sprünge möglichst klein ist – als geschlossene Runde, damit man an jeder
// Stelle einsteigen kann (dort, wo der Sekundenzeiger gerade endet).
//   1. Nächster-Nachbar: immer den Linienzug (und dessen Ende) nehmen, der
//      dem aktuellen Endpunkt am nächsten liegt.
//   2. 2-opt: Teilstücke der Runde umdrehen, solange das Sprünge spart.
static const int TOUR_MAX = 160;                 // 7-Segment 1–12: 60 Striche + 62 Segmente
static Stroke s_tour[TOUR_MAX];
static int    s_tourLen = 0;

static float tourGap(const Stroke &from, const Stroke &to)       // Sprung from.Ende → to.Anfang
{
  const float dx = strokeX(to, 0) - strokeX(from, 1), dy = strokeY(to, 0) - strokeY(from, 1);
  return sqrtf(dx * dx + dy * dy);
}

// Alle Linienzüge einer Tabelle an die Rundtour anhängen (bis TOUR_MAX)
static void tourAdd(const byte *table, int size)
{
  int i = 0;
  Stroke st;
  while (s_tourLen < TOUR_MAX && nextStroke(table, size, 0x00, i, st)) s_tour[s_tourLen++] = st;
}

// Linienzug umdrehen (Anfang und Ende tauschen)
static void reverseStroke(Stroke &st) { const int16_t tmp = st.a; st.a = st.b; st.b = tmp; }

// Rundtour aus Zifferblatt + Ziffern bauen und sortieren (siehe Erklärung oben)
static void buildTour(const uint8_t *digits, int digitsSize, bool quiet)
{
  s_tourLen = 0;
  tourAdd(DialData, sizeof(DialData));           // Minutenstriche: bei allen Zifferblättern gleich
  if (digits) {                                  // Zifferblatt 0–3: Stundenstriche + Ziffern
    tourAdd(DialHours, sizeof(DialHours));
    tourAdd(digits, digitsSize);
  } else {                                       // Bahnhof: Stundenbalken, keine Ziffern
    tourAdd(DialStation, sizeof(DialStation));
  }
  const int n = s_tourLen;
  if (n < 3) return;

  // 1. Nächster Nachbar
  for (int k = 1; k < n; k++) {
    int best = k; bool rev = false; float bestD = 1e9f;
    for (int j = k; j < n; j++) {
      float d = tourGap(s_tour[k - 1], s_tour[j]);
      if (d < bestD) { bestD = d; best = j; rev = false; }
      Stroke r = s_tour[j]; reverseStroke(r);
      d = tourGap(s_tour[k - 1], r);
      if (d < bestD) { bestD = d; best = j; rev = true; }
    }
    const Stroke tmp = s_tour[k]; s_tour[k] = s_tour[best]; s_tour[best] = tmp;
    if (rev) reverseStroke(s_tour[k]);
  }

  // 2. 2-opt auf der geschlossenen Runde: Abschnitt i+1 … j umdrehen
  //    (Reihenfolge UND Richtung jedes Linienzugs darin)
  for (int pass = 0; pass < 50; pass++) {
    bool improved = false;
    for (int i = 0; i < n - 1; i++) {
      for (int j = i + 1; j < n; j++) {
        const Stroke &A = s_tour[i], &B = s_tour[i + 1], &C = s_tour[j], &D = s_tour[(j + 1) % n];
        if ((j + 1) % n == i) continue;
        const float before = tourGap(A, B) + tourGap(C, D);
        Stroke Cr = C, Br = B; reverseStroke(Cr); reverseStroke(Br);
        const float after  = tourGap(A, Cr) + tourGap(Br, D);
        if (after + 0.01f < before) {
          for (int l = i + 1, r = j; l <= r; l++, r--) {
            Stroke tmp = s_tour[l]; s_tour[l] = s_tour[r]; s_tour[r] = tmp;
            reverseStroke(s_tour[l]);
            if (l != r) reverseStroke(s_tour[r]);
          }
          improved = true;
        }
      }
    }
    if (!improved) break;
  }

  float total = 0;
  for (int k = 0; k < n; k++) total += tourGap(s_tour[k], s_tour[(k + 1) % n]);
  if (!quiet)                              // beim automatischen Zifferblattwechsel nicht jede Minute protokollieren
    logMsg(tr("[Scope] Rundtour: %d Linienzuege, Spruenge gesamt %d DAC-Einheiten", "[Scope] round trip: %d polylines, jumps total %d DAC units"), n, (int)(total + 0.5f));
}

//*****************************************************************************
// Flimmerschutz
//*****************************************************************************
// Eine Röhre wirkt erst ab etwa 60–70 Bildern pro Sekunde ruhig. Wie lange ein
// Bild dauert, hängt von der Verweilzeit pro Schritt und von der Zahl der
// Schritte ab (Zifferblatt, Helligkeiten, Rücklauf). Nach jeder Änderung rechnet
// die Firmware deshalb die längste Verweilzeit aus, bei der noch FLICKER_MIN_FPS
// Bilder pro Sekunde erreicht werden – mit 15 % Reserve für Sprünge, Rundung
// und Rechenzeit. Ist im Webinterface mehr eingestellt, wird mit diesem
// Grenzwert gezeichnet; die gespeicherte Einstellung bleibt unverändert.
static volatile uint16_t g_beamMaxNs = 10000;   // Grenzwert für das aktuelle Bild (/api/status)

// Länge eines Linienzugs in DAC-Einheiten (wie beamMove: echte Länge, auch schräg)
static float strokeLen(const Stroke &st)
{
  const int a = st.a < st.b ? st.a : st.b, b = st.a < st.b ? st.b : st.a;
  float len = 0;
  for (int k = a; k < b; k += 2) {
    const float dx = (float)st.t[k + 2] - st.t[k], dy = (float)st.t[k + 3] - st.t[k + 1];
    len += sqrtf(dx * dx + dy * dy);
  }
  return len;
}

// Längste der 60 Stellungen eines Zeigers (stride = Byte je Stellung)
static float handMaxLen(const uint8_t *table, int size, int stride)
{
  float best = 0;
  for (int pos = 0; pos < 60; pos++) {
    int i = pos * stride;
    Stroke st;
    if (nextStroke(table, size, 0xFF, i, st)) { const float l = strokeLen(st); if (l > best) best = l; }
  }
  return best;
}

// Zeitbedarf eines gebremsten Sprungs (Profil ANALOG) in Schreibschritten – wie beamJump()
static float jumpSteps(float len, uint8_t speed)
{
  int n = (int)(len + 0.5f);
  if (n < 1) n = 1;
  const float land = speed < JUMP_LANDING ? speed : JUMP_LANDING;
  float steps = 0;
  for (int k = 1; k <= n; k++) {
    const int r = n - k;
    steps += 1.0f / (land + (speed - land) * (float)(r < JUMP_RAMP ? r : JUMP_RAMP) / JUMP_RAMP);
  }
  return steps;
}

// Längste flimmerfreie Verweilzeit (ns pro Schritt) für die aktuelle Rundtour.
// Mit fester Bildrate (nur Profil DIGITAL) gilt statt FLICKER_MIN_FPS die feste
// Bildrate: Ein Bild muss nur in 1/FIXED_FPS Sekunden passen.
static int minFps(uint8_t profile, bool fixedFps)
{
  return profile == 1 && fixedFps ? FIXED_FPS : FLICKER_MIN_FPS;
}

static uint16_t flickerLimitNs(uint8_t tickPct, uint8_t digitPct, uint8_t handPct,
                               uint8_t profile, uint8_t jumpSpeed, bool zblank,
                               bool fixedFps, uint16_t jumpSettleNs)
{
#if FLICKER_MIN_FPS > 0
  static float hands = -1;                                 // Zeigerlängen ändern sich nie
  if (hands < 0) hands = handMaxLen(HrPtrData, sizeof(HrPtrData), 9) + handMaxLen(MinPtrData, sizeof(MinPtrData), 9);
  static float sec = -1;
  if (sec < 0) sec = handMaxLen(SecPtrData, sizeof(SecPtrData), 5);
  const bool braked = !zblank && profile == 0 && jumpSpeed > 0;   // gefahrene Sprünge kosten Zeit
  float steps = handPct / 100.0f * (hands + 2) + sec + 1;          // Sekundenzeiger: 2 × halbe Helligkeit
  int jumps = 4;
  for (int k = 0; k < s_tourLen; k++) {
    const Stroke &st = s_tour[k];
    const bool tick = st.t == DialData || st.t == DialHours || st.t == DialStation;
    const uint8_t pct = tick ? tickPct : digitPct;
    if (!pct) continue;
    steps += (strokeLen(st) + 1) * pct / 100.0f;           // +1: Verweilen am Startpunkt
    jumps++;
    if (braked) steps += jumpSteps(tourGap(st, s_tour[(k + 1) % s_tourLen]), jumpSpeed);
  }
  const float jumpNs = zblank ? (float)ZBLANK_SETTLE_NS : profile == 1 ? (float)jumpSettleNs : 0.0f;
  const float budgetNs = 1e9f / minFps(profile, fixedFps) * 0.85f - jumps * jumpNs;
  float lim = budgetNs / steps;
  if (lim < 1000) lim = 1000;                               // Untergrenze des Reglers
  if (lim > 10000) lim = 10000;
  return (uint16_t)lim;
#else
  (void)tickPct; (void)digitPct; (void)handPct; (void)profile; (void)jumpSpeed; (void)zblank;
  (void)fixedFps; (void)jumpSettleNs;
  return 10000;                                             // Flimmerschutz aus
#endif
}

// Ende eines Bildes: Bildzähler erhöhen und – bei fester Bildrate im Profil DIGITAL –
// am Endpunkt warten, bis 1/FIXED_FPS seit Bildbeginn vergangen ist. War das Bild
// länger, beginnt das nächste sofort (der Takt wird dann neu gesetzt).
static void IRAM_ATTR frameDone()
{
  g_frameCount = g_frameCount + 1;                     // für die Bildrate im Webinterface
#if !defined EXCEL
  uint32_t now = ESP.getCycleCount();
  g_drawUs = (now - s_frameStart) / s_cpuMhz;          // reine Zeichendauer, ohne Warten
  if (g_fixedFps && g_scopeProfile == 1) {
    const uint32_t end = s_frameStart + s_frameCycles;
    if ((int32_t)(now - end) < 0) {
      // Pausenende für den uiTask veröffentlichen: Er frischt das OLED nur in der Pause auf
      // (dessen SPI-Übertragung und Rechenlast stören dann keine gezeichnete Linie)
      g_pauseUntilUs = (micros() + (end - now) / s_cpuMhz) | 1;      // nie 0
      while ((int32_t)(ESP.getCycleCount() - end) < 0) { }
      g_pauseUntilUs = 0;
      now = end;
    }
    s_deadline = ESP.getCycleCount();                  // Zeitplan nach dem Warten neu setzen
  }
  s_frameStart = now;
#endif
}

//*****************************************************************************
// scopeTask – Core 1: zeichnet endlos Zifferblatt + Zeiger
//*****************************************************************************
// Ablauf eines Bildes (Strahl startet in der Mitte):
//   1. Stundenzeiger, Minutenzeiger      (schmale Nadeln ab der Mitte)
//   2. Sekundenzeiger Mitte → Spitze     (halbe Helligkeit)
//   3. Rundtour Zifferblatt + Ziffern    (Einstieg nahe der Sekundenzeiger-Spitze,
//                                          endet wieder dort)
//   4. Sekundenzeiger Spitze → Mitte     (halbe Helligkeit, ersetzt den Rücksprung)
// Danach beginnt sofort das nächste Bild – außer bei fester Bildrate (frameDone).
//
// Zeigertabellen (DataTable.h) enthalten je 60 vorberechnete Stellungen:
//   HrPtrData, MinPtrData: 60 × 9 Byte  (4 Punkte = schmale Nadel + 0xFF)
//   SecPtrData:            60 × 5 Byte  (2 Punkte Spitze, Mitte + 0xFF)
// Der Offset "Stellung × Eintragslänge" wählt die passende Stellung aus.
// IRAM_ATTR: Der Compiler setzt PlotTable()/nextStroke() hier inline ein –
// damit auch diese Bildschleife ohne Flash-Cache-Zugriffe gleichmäßig läuft.
static void IRAM_ATTR scopeTask(void *)
{
  // Dieser Task gibt Core 1 nie frei (kein vTaskDelay). Der Idle-Task von
  // Core 1 kommt daher nie dran – falls dessen Watchdog in der verwendeten
  // Core-Version aktiv ist, würde er auslösen. Deshalb hier abschalten.
  disableCore1WDT();
  dacInit();
  logMsg(tr("[Scope] laeuft auf Core %d", "[Scope] running on core %d"), xPortGetCoreID());

  uint32_t secCycles = s_stepCycles / 2;                  // Sekundenzeiger: 2 × halbe Helligkeit
  int builtDial = -1;                                     // Zifferblatt der aktuellen Rundtour
  uint16_t builtNs = g_beamNs;                            // Timing, mit dem gerade gezeichnet wird
  uint8_t  builtJump = g_jumpSpeed;
  uint16_t limitNs = 10000;                               // Flimmerschutz: längste flimmerfreie Verweilzeit
  uint16_t loggedLimit = 0;                               // zuletzt gemeldete Begrenzung (0 = keine)
  uint8_t  lTick = 0, lDigit = 0, lHand = 0, lProf = 0xFF, lJump = 0; bool lZ = false, lFix = false;
  uint16_t lSettle = g_jumpSettleNs;

  for (;;) {
    // Zifferblatt gewechselt (Webinterface)? Rundtour zwischen zwei Bildern neu
    // berechnen. Dauert einige ms – der Strahl steht so lange (einmaliger Punkt).
    const int dial = g_dialStyle;
    bool newLimit = false, quiet = false;
    if (dial != builtDial) {
      int size;
      const uint8_t *digits = dialDigits(dial, size);
      quiet = g_dialQuiet && builtDial >= 0;   // automatischer Wechsel: Rundtour und Flimmerschutz still neu rechnen
      g_dialQuiet = false;
      buildTour(digits, size, quiet);
      builtDial = dial;
      newLimit = true;
    }

    // Flimmerschutz: Grenzwert neu rechnen, wenn sich Zifferblatt, Helligkeiten,
    // Profil, Rücklauf-Tempo oder Dunkeltastung geändert haben
    const uint8_t tick = g_tickPct, digit = g_digitPct, hand = g_handPct, prof = g_scopeProfile, jump = g_jumpSpeed;
    const bool zb = g_zblank, fix = g_fixedFps;
    const uint16_t settle = g_jumpSettleNs;
    if (settle != lSettle) {                              // Verweilen nach Sprüngen geändert (Webinterface)
      s_jumpSettleCycles = (uint32_t)((uint64_t)settle * getCpuFrequencyMhz() / 1000ULL);
    }
    if (newLimit || tick != lTick || digit != lDigit || hand != lHand || prof != lProf || jump != lJump || zb != lZ ||
        fix != lFix || settle != lSettle) {
      lTick = tick; lDigit = digit; lHand = hand; lProf = prof; lJump = jump; lZ = zb; lFix = fix; lSettle = settle;
      limitNs = flickerLimitNs(tick, digit, hand, prof, jump, zb, fix, settle);
      g_beamMaxNs = limitNs;
    }

    // Strahlgeschwindigkeit oder Rücklauf-Tempo geändert? Zwischen zwei Bildern übernehmen –
    // höchstens bis zum flimmerfreien Grenzwert.
    const uint16_t setNs = g_beamNs;
    const uint16_t useNs = setNs < limitNs ? setNs : limitNs;
    if (useNs != builtNs || jump != builtJump) {
      builtNs = useNs; builtJump = jump;
      beamTiming(builtNs, builtJump);
      secCycles = s_stepCycles / 2;
    }
    const uint16_t limited = setNs > limitNs ? limitNs : 0;
    if (limited != loggedLimit) {
      loggedLimit = limited;
      if (quiet) {}                                       // automatischer Zifferblattwechsel: nicht protokollieren
      else if (limited) logMsg(tr("[Scope] Flimmerschutz: Verweilzeit %u statt %u ns (mind. %d Bilder/s)",
                             "[Scope] flicker guard: dwell time %u instead of %u ns (at least %d frames/s)"),
                          (unsigned)limited, (unsigned)setNs, minFps(prof, fix));
      else         logMsg(tr("[Scope] Flimmerschutz: eingestellte Verweilzeit gilt wieder",
                             "[Scope] flicker guard: set dwell time applies again"));
    }

    // Bildverschiebung einmal pro Bild übernehmen; das Testbild bleibt fest stehen
    s_ox = g_testPattern ? 0 : g_shiftX;
    s_oy = g_testPattern ? 0 : g_shiftY;

    // BOOT-Taster gehalten: Ziel-Profil bzw. RESET und Countdown statt der Uhr
    const uint8_t msg = g_scopeMsg;
    if (msg) {
      s_ox = s_oy = 0;
      const uint8_t *word = msg == 1 ? MsgAnalog : msg == 2 ? MsgDigital : MsgReset;
      const int wsize     = msg == 1 ? sizeof(MsgAnalog) : msg == 2 ? sizeof(MsgDigital) : sizeof(MsgReset);
      static const uint8_t *const DIG[10] = { MsgDigit0, MsgDigit1, MsgDigit2, MsgDigit3, MsgDigit4,
                                              MsgDigit5, MsgDigit6, MsgDigit7, MsgDigit8, MsgDigit9 };
      static const int DIGS[10] = { sizeof(MsgDigit0), sizeof(MsgDigit1), sizeof(MsgDigit2), sizeof(MsgDigit3), sizeof(MsgDigit4),
                                    sizeof(MsgDigit5), sizeof(MsgDigit6), sizeof(MsgDigit7), sizeof(MsgDigit8), sizeof(MsgDigit9) };
      const int d = g_scopeMsgDigit % 10;
      PlotTable(word, wsize, 0x00, 0);
      PlotTable(DIG[d], DIGS[d], 0x00, 0);
      frameDone();
      continue;
    }

    // Testbild (Einstellungen → Testbild): Rahmen, Kreis, Mittelkreuz statt der Uhr –
    // zum Einstellen von Position, Größe, X/Y-Verhältnis und Fokus am Oszilloskop
    if (g_testPattern) {
      PlotTable(TestData, sizeof(TestData), 0x00, 0);
      frameDone();
      continue;
    }

    // Uhrzeit einmal pro Bild atomar lesen, damit alle drei Zeiger
    // garantiert zur selben Sekunde gehören.
    const uint32_t t = g_timePacked;
    const int h = (t >> 16) & 0xFF;
    const int m = (t >> 8)  & 0xFF;
    const int s =  t        & 0xFF;

    // Stundenzeiger in 60 Schritten: 5 Schritte pro Stunde, plus 1 Schritt
    // je 12 Minuten – er wandert also wie bei einer echten Uhr mit.
    const int hpos = (h % 12) * 5 + m / 12;

    // 1. Stunden- und Minutenzeiger
    // Helligkeit 0–100 % der normalen Verweilzeit; 0 % = nicht zeichnen
    const int handPct = g_handPct;
    if (handPct > 0) {
      PlotTable(HrPtrData,  sizeof(HrPtrData),  0xFF, 9 * hpos, handPct);
      PlotTable(MinPtrData, sizeof(MinPtrData), 0xFF, 9 * m,    handPct);
    }

    // 2. Sekundenzeiger hin: Tabelle = [Spitze, Mitte] → Stroke Mitte→Spitze
    const Stroke secOut  = { SecPtrData, (int16_t)(5 * s + 2), (int16_t)(5 * s) };
    const Stroke secBack = { SecPtrData, (int16_t)(5 * s),     (int16_t)(5 * s + 2) };
    drawStroke(secOut, secCycles);

    // 3. Rundtour, Einstieg beim Linienzug, der der Zeigerspitze am nächsten liegt
    int start = 0, bestD = 1 << 30;
    for (int k = 0; k < s_tourLen; k++) {
      const int dx = strokeX(s_tour[k], 0) - lastx, dy = strokeY(s_tour[k], 0) - lasty;
      if (dx * dx + dy * dy < bestD) { bestD = dx * dx + dy * dy; start = k; }
    }
    // Striche (Tabellen DialData, DialHours, DialStation) und Ziffern mit eigener Helligkeit:
    // 0–100 % der normalen Verweilzeit pro Schritt, 0 % = ausgeblendet
    const uint32_t tickCycles  = (uint32_t)((uint64_t)s_stepCycles * g_tickPct  / 100);
    const uint32_t digitCycles = (uint32_t)((uint64_t)s_stepCycles * g_digitPct / 100);
    for (int k = 0; k < s_tourLen; k++) {
      const Stroke &st = s_tour[(start + k) % s_tourLen];
      const uint32_t c = (st.t == DialData || st.t == DialHours || st.t == DialStation) ? tickCycles : digitCycles;
      if (c) drawStroke(st, c);
    }

    // 4. Sekundenzeiger zurück zur Mitte (statt eines langen Rücksprungs)
    drawStroke(secBack, secCycles);
    frameDone();

#if defined EXCEL
    // Diagnosemodus: nach einem Bild anhalten (alle Punkte wurden ausgegeben)
    Serial.println("EXCEL-Ausgabe beendet.");
    vTaskSuspend(nullptr);
#endif
    // Bewusst kein vTaskDelay(): jede Pause wäre als heller Punkt sichtbar.
  }
}
