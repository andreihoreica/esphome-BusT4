[EN] English version first | [RO] Varianta în română mai jos

NICE GATE CHANGES (Robus 600 / ROBUSR10 control unit, firmware FG01d) – 2026-11-26
==================================================================================

Board: LilyGo T-CAN485 (ESP32), ESPHome 2026.11.1, local component my_components/bus_t4
(derived from makstech/esphome-BusT4, with own additions: send_it4_cmd, is_ready).
 
 
1. SUMMARY
----------
- The configuration register map in the component was WRONG for Robus. Fixed and verified
  by reading the values directly from the control unit.
- HA switches and numbers now read the REAL value from the control unit (no longer
  optimistic, and nothing is written to the control unit when the ESP boots).
- Added: generic parameter read (GET), "Photocell" entity (from the control unit messages), remote sensors, speed and force on
  the correct registers, L3 wait time, diagnostic button.
- Removed: "Peak mode" (does not exist on Robus) and the old speed/force numbers (they wrote
  to the wrong registers).
 
 
2. REGISTER MAP – VERIFIED ON ROBUSR10
--------------------------------------
Confirmed by reading (GET) and consistent with pruwait/Nice_BusT4, srepenko/Nice_BusT4
and bpietroiu/esphome-nice-bidiwifi.
 
  Register  Meaning                              Value read / set
  0x42      Opening speed (%)                    100 → 90
  0x43      Closing speed (%)                    100 → 90
  0x45      Slow-down speed, opening (%)         22 → 30
  0x46      Slow-down speed, closing (%)         22
  0x4A      Opening force (%)                    70
  0x4B      Closing force (%)                    70 → 50
  0x80      L1 Automatic closing                 1 (ON)
  0x81      Pause time (s)                       1 → 30
  0x84      L2 Close after photo                 1 (ON)
  0x85      Close-after-photo wait (s)           1 → 5   (value 2 is not accepted, reverts to 5)
  0x88      L3 Always close                      0 → 1 (ON)
  0x89      L3 wait before closing (s)           5
  0x8A      L3 mode (meaning not confirmed)      32 (0x20)
  0x8C      Standby                              1 (ON)
  0x94      Pre-flash                            1 (ON)
  0x82, 0x83, 0x93                               DO NOT EXIST on Robus (error response FD)
 
Old (wrong) map in the component and its real effect:
  - "L2" wrote 0x81      → actually the PAUSE TIME (on = 1 s, off = 0 s)
  - "L3" wrote 0x82      → non-existent register (no effect)
  - "Standby" wrote 0x83 → non-existent register (no effect)
  - "Peak" wrote 0x84    → actually L2 (off = disabled L2)
  - "Pre-Flash" wrote 0x85 → actually the close-after-photo wait time
  - "Pause duration" wrote 0x88 → actually L3 (any value > 0 enabled it)
  - "Opening/closing speed/force" wrote 0x90/0x91/0x92 → start-up settings, not speed/force
  Observed consequence: the real pause was 1 s, rewritten by the "L2" switch on every ESP boot.
 
 
3. COMPONENT CHANGES (my_components/bus_t4/cover/)
--------------------------------------------------
cover.h / cover.cpp / __init__.py
 
- NEW request_config(reg): GET on any register; the response is cached and logged
  ("Config 0x.. = ..", INFO on change, DEBUG when unchanged).
- NEW get_config_value(reg): last value read for any register 0x00–0xFF
  (-1 if unknown). Used from the YAML lambdas.
- NEW request_io_state(): manual GET on 0xD1 (I/O diagnostics).
- NEW periodic I/O polling (0xD1) when the photocell sensor is configured:
  1 s while the gate is not closed, 10 s while closed; no polling while moving on Robus
  (options: io_poll_interval, io_poll_interval_closed, io_poll_while_moving).
- NEW binary_sensor "photocell": configurable byte/mask (photocell_byte, default 2;
  photocell_mask, default 0x04 – the bidiwifi mapping). NOT yet confirmed on Robus.
- NEW INFO log "INF_IO changed: .." on every change of the I/O response
  (to identify the photocell bit).
- NEW optional auto_close_state / photo_close_state (binary_sensor) + configurable registers
  (default 0x80 / 0x84) and config_readback_interval. Not used in the final YAML
  (the switches read directly from the control unit).
- FIX the periodic I/O response can no longer overwrite position/state while the gate is
  moving (limit-switch confirmation only when idle or when confirmation was requested).
- The value cache (config_cache_) was extended to 256 registers (initialised in setup()).
- NEW (27.11) optional text_sensor "io_raw": the full 0xD1 response (14 bytes, hex) published to HA on
  every change so it is kept in history ("INF_IO brut" entity); the "INF_IO changed" log now shows the
  whole payload, not just 5 bytes.
- NEW (01.12) photocell from the control unit's messages, not from 0xD1: status broadcast 0x88 (04.02.88.CC)
  arrives on every photocell event while moving. CC≠00 (seen 0A, 19) = beam interrupted (followed by a
  reversal); CC=00 = clear (during opening only 00 appears → 1.5 s pulse). Detected is held max. 3 s if the
  clear message is missing and reset on 0x84/0x85/0x05. With the gate standing open the control unit sends
  nothing: a passage is inferred from the L2 pre-flash (0x85) arriving ≥4 s before the pause ends with no
  0x88 in the same cycle → 2 s pulse. Bit 0x08 of 0xD1 is NO longer used (it is the lamp, see section 6).
- NEW (01.12) remote sensors (OXI): binary_sensor "remote_pressed" and text_sensor "remote_button"
  ("BB.DD", e.g. 01.80), from the OXI packet 00.FF.00.0A … 0A 81 <button> <data>; 3 s safety auto-off.
- NEW (01.12) travel-overrun watchdog: if the gate is "moving" longer than the learned duration + 3 s,
  a status confirmation is requested every 3 s (the end-of-travel message can be lost on Robus).
- FIX (01.12) duration auto-learn: cancelled on reversal, starts only from a confirmed end position while
  idle, rejects a duration below 60% of the other direction; an implausible stored duration is repaired on load.
- NEW option io_poll_interval_open (default 1 s).
- NEW (02.12) real position from the encoder: while moving the control unit sends 04.40.DD.HH.LL about every
  second (DD 02/03 = opening/closing, HHLL = 0…~4550). Used directly for the percentage, partial-position
  stops and mid-travel stops; time-based estimation is only a fallback, extrapolated from the last encoder
  value. If the 0x83/0x84 start message is lost, the movement is picked up from the encoder.
- NEW (02.12) position saved to flash ~2 s after every stop (only if confirmed and changed); restored at boot
  and confirmed by the control unit: open/closed wins, "stopped" (0x01/0x10) keeps the saved position
  (forced to 5%/95% if it was an end position).
- FIX (02.12) STOP from HA: the control unit sends only 0x88 with context 0x19 and no other status. The
  photocell sends the same 0x88, but followed within ~50 ms by a reversal (0x83/0x84). Rule: reversal within
  800 ms = photocell, otherwise = gate stopped. Before, STOP falsely lit the photocell and the gate stayed
  "opening".
- NEW (02.12) if the encoder is silent for > 2.5 s while moving, the control unit status is requested.
- NEW (02.12) partial positions via the encoder (cover.control / set_position): stop issued 0.6 s early based
  on the measured speed; final position extrapolated to the moment of the stop (0x88). A Step-by-Step stop sent
  over the bus is treated by the control unit as STOP (no L1 pause), so with L1 on the ESP sends CLOSE after
  the 0x81 pause (cancelled by any command, the remote or any movement).
- NEW (02.12) photocell also inferred with the gate stopped mid-travel from the bus: a 0x85 pre-flash with no
  ESP command or remote press = L2 after a passage. A remote stop (0x10) is treated as "open" (L1 pause).
- NEW (02.12) remote: initial state Off and last button kept in flash (no more "Unknown").
 
 
4. CHANGES IN nice.yaml
-----------------------
- Switches (template, NON-optimistic, read from the control unit; write + re-read after 700 ms):
    Automatic Closing (L1)   → 0x80
    Close after Photo (L2)   → 0x84
    Always Close (L3)        → 0x88
    Standby Mode             → 0x8C
    Pre-Flash                → 0x94
- Numbers (template, read from the control unit, 5 s update; write + re-read):
    Pause Duration (s)                       → 0x81 (0–250)
    Close-after-Photo Wait (s)               → 0x85 (0–30)
    L3 Wait before Closing (s)               → 0x89 (0–250)
    Opening / Closing Speed (%)              → 0x42 / 0x43 (10–100)
    Opening / Closing Slow-down Speed (%)    → 0x45 / 0x46 (10–100)
    Opening / Closing Force (%)              → 0x4A / 0x4B (10–100)
- Diagnostic sensor "L3 Mode (raw value 0x8A)" (read-only).
- binary_sensor "Gate Photocell" (in cover: photocell) and text_sensor "INF_IO brut" (in cover: io_raw).
- (01.12) photocell_active_low: true, io_poll_while_moving: false; photocell_byte/photocell_mask removed;
  added remote_pressed "Telecomanda Apasata" and remote_button "Telecomanda Ultimul Buton".
- Diagnostic button "Read control unit parameters" (logs all registers above + I/O).
- Automatic parameter re-read: ~15 s after boot and every 60 s (interval).
- REMOVED: "Peak Mode (Max power)" switch, the old "Opening/Closing Speed/Motor Force"
  numbers (0x90–0x92), the l1_state global, the "L1/L2 read from control unit" entities.
- REMOVED: the comment containing the WiFi SSID/password in plain text.
- Note: the ESP no longer writes anything to the control unit at boot (restore_mode/optimistic removed).
 
 
5. HOME ASSISTANT CONFIGURATION (not part of the repo, for reference)
---------------------------------------------------------------------
- "Gate Approach" zone 275 m → 290 m; Bayesian sensors aligned to 290 m (poarta.yaml).
- V10 (approach zone): L1/L2 switched off before Open&Lock, checked every 5 s while the
  gate stays open (90 s), switched back on after Unlock&Close with a 30 s check.
- NEW "Nice Gate: State check after restart" (ha_ready event): L1/L2, gate left open,
  lock state, board unavailable (notification with confirmation, repeated every 2 min).
- NEW "Nice Gate: Ensure L1/L2 on opening" (>40% open, ignores the false value at ESP boot,
  does not run while V10 is active).
- poarta.yaml: removed the old MQTT entities "Poarta Nice Robus 600" and "Stare Blocare Poarta".
- Gate dashboard: reorganised (Control / Control unit settings / Diagnostics).
- (01.12) Dashboard: added "Remote pressed" and "Remote – last button"; "INF_IO brut" removed from the
  dashboard (the entity stays in ESPHome for diagnostics).
 
 
6. TEST STATUS
--------------
- Parameter read/write: TESTED on ROBUSR10 (all registers in section 2).
- Photocell: TEST FAILED with the bidiwifi mapping (27.11). Bit 0x08 of 0xD1 byte 4, first taken for the
  photocell, turned out to be the lamp/direction (blinks with the pre-flash; no change on a passage with the
  gate open even when read every 0.3 s). The detections on 27 and 30.11 were the pre-flash. WITHDRAWN.
- Photocell from 0x88: TESTED (29.11–01.12, ~9 passages) – instant during closing (with reversal) and opening.
- Photocell with the gate standing open (inferred from the L2 pre-flash): TESTED 02.12 07:01 – pre-flash after
  17.1 s (pause 30 s) → "passage while open inferred", sensor ON for 2 s, then normal closing.
- Remote: TESTED 02.12 (press 01.80 / release 00.00).
- Encoder position: TESTED 02.12 (opening, closing, remote stop at 74% → status 0x10).
- Partial positions: TESTED 02.12 11:05 – 25% → 25.4%, 75% → 74.3%; automatic close after 30 s in both cases.
- STOP from HA + ESP restart: TESTED 02.12 09:36 – stopped at 52% (0x88/0x19 without reversal), saved,
  restored after restart (control unit: 0x01), then normal close from HA.
- Watchdog and auto-learn: TESTED (close duration repaired to 26.4 s; open learned 24.9 s, 5% deviation →
  unchanged).
- Meaning of the 0x8A value (L3 mode = 32) – not confirmed.
 
 
7. SHORT TEXT FOR THE UPDATE NOTIFICATION
-----------------------------------------
Nice gate update (Robus): fixed the configuration register map (L2, L3, standby, pause,
pre-flash, speed and force were written to the wrong registers). All settings are now read
from the control unit and are no longer rewritten when the ESP boots. Added: speed / force /
slow-down on the correct registers, L3 wait time, generic parameter read, diagnostic button
a photocell sensor (from the control unit's messages) and remote sensors. Removed: "Peak mode" and the old speed/force numbers.
WARNING: after updating, check L2, pause time and force in HA – the old values may have been
altered by the wrong map.



==================================================================================
==================================================================================

MODIFICĂRI POARTĂ NICE (Robus 600 / centrala ROBUSR10, firmware FG01d) – 26.11.2026
==================================================================================

Placă: LilyGo T-CAN485 (ESP32), ESPHome 2026.11.1, componenta locală my_components/bus_t4
(derivată din makstech/esphome-BusT4, cu adăugiri proprii: send_it4_cmd, is_ready).
 
 
1. REZUMAT
----------
- Harta registrelor de configurare din componentă era GREȘITĂ pentru Robus. Corectată și
  verificată prin citire directă din centrală.
- Switch-urile și numerele din HA citesc acum valoarea REALĂ din centrală (nu mai sunt
  optimiste și nu mai scriu nimic în centrală la pornirea ESP-ului).
- Adăugate: citirea oricărui parametru (GET), entitatea „Fotocelulă” (din mesajele centralei), senzori de telecomandă, viteză și
  forță pe registrele corecte, timpul de așteptare L3, butonul de diagnoză.
- Eliminate: „Mod Peak” (nu există pe Robus) și vechile numere de viteză/forță (scriau în
  registre greșite).
 
 
2. HARTA REGISTRELOR – VERIFICATĂ PE ROBUSR10
---------------------------------------------
Confirmată prin citire (GET) și concordantă cu pruwait/Nice_BusT4, srepenko/Nice_BusT4
și bpietroiu/esphome-nice-bidiwifi.
 
  Registru  Semnificație                         Valoare citită / setată
  0x42      Viteză deschidere (%)                100 → 90
  0x43      Viteză închidere (%)                 100 → 90
  0x45      Viteză încetinire deschidere (%)     22 → 30
  0x46      Viteză încetinire închidere (%)      22
  0x4A      Forță deschidere (%)                 70
  0x4B      Forță închidere (%)                  70 → 50
  0x80      L1 Închidere automată                1 (ON)
  0x81      Timp pauză (s)                       1 → 30
  0x84      L2 Închidere după foto               1 (ON)
  0x85      Așteptare după foto (s)              1 → 5   (valoarea 2 nu e acceptată, revine la 5)
  0x88      L3 Închide mereu                     0 → 1 (ON)
  0x89      L3 așteptare înainte de închidere(s) 5
  0x8A      L3 mod (semnificație neconfirmată)   32 (0x20)
  0x8C      Standby                              1 (ON)
  0x94      Pre-flash                            1 (ON)
  0x82, 0x83, 0x93                               NU EXISTĂ pe Robus (răspuns eroare FD)
 
Harta veche (greșită) din componentă și efectul real:
  - „L2” scria 0x81      → de fapt TIMPUL DE PAUZĂ (on = 1 s, off = 0 s)
  - „L3” scria 0x82      → registru inexistent (fără efect)
  - „Standby” scria 0x83 → registru inexistent (fără efect)
  - „Peak” scria 0x84    → de fapt L2 (off = dezactiva L2)
  - „Pre-Flash” scria 0x85 → de fapt așteptarea după foto
  - „Durată pauză” scria 0x88 → de fapt L3 (orice valoare > 0 îl pornea)
  - „Viteză deschidere/închidere/forță” scriau 0x90/0x91/0x92 → setări de pornire, nu viteză/forță
  Consecință observată: pauza reală era 1 s, rescrisă de switch-ul „L2” la fiecare boot al ESP-ului.
 
 
3. MODIFICĂRI ÎN COMPONENTĂ (my_components/bus_t4/cover/)
---------------------------------------------------------
cover.h / cover.cpp / __init__.py
 
- NOU request_config(reg): GET pe orice registru; răspunsul e reținut și logat
  („Config 0x.. = ..”, INFO la schimbare, DEBUG dacă e neschimbat).
- NOU get_config_value(reg): ultima valoare citită pentru orice registru 0x00–0xFF
  (-1 dacă nu e cunoscută). Folosit din lambda-urile YAML.
- NOU request_io_state(): GET manual pe 0xD1 (diagnoza I/O).
- NOU interogare periodică I/O (0xD1) dacă e configurat senzorul de fotocelulă:
  1 s cât poarta nu e închisă, 10 s cât e închisă; fără interogări în mișcare pe Robus
  (opțiuni: io_poll_interval, io_poll_interval_closed, io_poll_while_moving).
- NOU binary_sensor „photocell”: byte/mask configurabile (photocell_byte, implicit 2;
  photocell_mask, implicit 0x04 – maparea bidiwifi). NECONFIRMAT încă pe Robus.
- NOU log INFO „INF_IO changed: ..” la fiecare schimbare a răspunsului I/O
  (pentru identificarea bitului fotocelulei).
- NOU opțional auto_close_state / photo_close_state (binary_sensor) + registre configurabile
  (implicit 0x80 / 0x84) și config_readback_interval. Nefolosite în YAML-ul final
  (switch-urile citesc direct din centrală).
- FIX răspunsul I/O periodic nu mai poate suprascrie poziția/starea cât poarta e în mișcare
  (confirmarea prin capete de cursă doar în repaus sau la confirmare cerută).
- Memoria de valori (config_cache_) a fost extinsă la 256 de registre (inițializată în setup()).
- NOU (27.11) text_sensor opțional „io_raw”: răspunsul complet 0xD1 (14 octeți, hex) publicat în HA la
  fiecare schimbare, ca să rămână în istoric (entitatea „INF_IO brut”); logul „INF_IO changed” arată acum
  tot payload-ul, nu doar 5 octeți.
- NOU (01.12) fotocelulă din mesajele centralei, nu din 0xD1: broadcast-ul de stare 0x88 (04.02.88.CC)
  apare la fiecare eveniment de fotocelulă în mișcare. CC≠00 (văzut 0A, 19) = fascicul întrerupt (urmat de
  inversare); CC=00 = liber (la deschidere apare doar 00 → impuls de 1,5 s). Starea Detectat se ține max. 3 s
  dacă mesajul de eliberare lipsește și se resetează la 0x84/0x85/0x05. Cu poarta oprită deschisă centrala nu
  trimite nimic: trecerea e dedusă din pre-flash-ul L2 (0x85) venit cu ≥4 s înainte de finalul pauzei și fără
  0x88 în același ciclu → impuls de 2 s. Bitul 0x08 din 0xD1 NU mai e folosit (e lampa, vezi secțiunea 6).
- NOU (01.12) senzori telecomandă (OXI): binary_sensor „remote_pressed” și text_sensor „remote_button”
  („BB.DD”, ex. 01.80), din pachetul OXI 00.FF.00.0A … 0A 81 <buton> <date>; auto-off de siguranță la 3 s.
- NOU (01.12) watchdog de depășire a cursei: dacă poarta „se mișcă” mai mult decât durata învățată + 3 s,
  cere confirmarea stării la fiecare 3 s (mesajul de capăt de cursă se poate pierde pe Robus).
- FIX (01.12) auto-învățarea duratei: anulată la inversare, pornește doar din capăt de cursă confirmat în
  repaus, respinge o durată sub 60% din cealaltă direcție; la încărcare o durată implauzibilă e reparată.
- NOU opțiune io_poll_interval_open (implicit 1 s).
- NOU (02.12) poziție reală din encoder: în mișcare centrala trimite la ~1 s 04.40.DD.HH.LL (DD 02/03 =
  deschidere/închidere, HHLL = 0…~4550). Folosită direct pentru procent, oprire la poziție parțială și oprire
  la mijloc; estimarea pe timp rămâne doar ca rezervă, extrapolând de la ultima valoare din encoder.
  Dacă mesajul de pornire 0x83/0x84 se pierde, mișcarea e preluată din encoder.
- NOU (02.12) poziția salvată în flash la ~2 s după fiecare oprire (doar dacă e confirmată și s-a schimbat);
  la repornire e restaurată, iar centrala o confirmă: deschis/închis are prioritate, „oprită” (0x01/0x10)
  păstrează poziția salvată (forțată la 5%/95% dacă era un capăt de cursă).
- FIX (02.12) STOP din HA: centrala trimite doar 0x88 cu context 0x19, fără alt mesaj de stare. Fotocelula
  dă același 0x88, dar urmat în ~50 ms de inversare (0x83/0x84). Regula: inversare în 800 ms = fotocelulă,
  altfel = poartă oprită. Înainte, STOP-ul aprindea fals fotocelula și poarta rămânea „în deschidere”.
- NOU (02.12) dacă encoderul tace > 2,5 s în mișcare, se cere starea centralei.
- NOU (02.12) poziții parțiale prin encoder (cover.control / set_position): oprire anticipată cu 0,6 s pe baza
  vitezei măsurate; poziția finală extrapolată până la momentul opririi (0x88). Oprirea Pas-cu-Pas de pe bus
  e tratată de centrală ca STOP (fără pauză L1), deci cu L1 activ ESP-ul trimite INCHIDE după pauza 0x81
  (anulat de orice comandă, telecomandă sau mișcare).
- NOU (02.12) fotocelulă dedusă și cu poarta oprită la mijloc de pe bus: pre-flash 0x85 fără comandă de la ESP
  sau telecomandă = L2 după o trecere. Oprirea din telecomandă (0x10) e tratată ca „deschis” (pauză L1).
- NOU (02.12) telecomanda: stare inițială Off și ultimul buton păstrat în flash (nu mai apare „Unknown”).
 
 
4. MODIFICĂRI ÎN nice.yaml
--------------------------
- Switch-uri (template, NE-optimiste, citesc din centrală; scriere + recitire după 700 ms):
    Închidere Automată (L1)  → 0x80
    Închidere după Foto (L2) → 0x84
    Închide Mereu (L3)       → 0x88
    Mod Standby              → 0x8C
    Pre-Flash                → 0x94
- Numere (template, citesc din centrală, update 5 s; scriere + recitire):
    Durată Pauză (s)                         → 0x81 (0–250)
    Așteptare după Foto (s)                  → 0x85 (0–30)
    L3 Așteptare înainte de închidere (s)    → 0x89 (0–250)
    Viteză Deschidere / Închidere (%)        → 0x42 / 0x43 (10–100)
    Viteză Încetinire Deschidere / Închidere → 0x45 / 0x46 (10–100)
    Forță Deschidere / Închidere (%)         → 0x4A / 0x4B (10–100)
- Senzor diagnostic „L3 Mod (valoare brută 0x8A)” (doar citire).
- binary_sensor „Fotocelulă Poartă” (în cover: photocell) și text_sensor „INF_IO brut” (în cover: io_raw).
- (01.12) photocell_active_low: true, io_poll_while_moving: false; photocell_byte/photocell_mask eliminate;
  adăugate remote_pressed „Telecomandă Apăsată” și remote_button „Telecomandă Ultimul Buton”.
- Buton diagnostic „Citește parametri centrală” (loghează toate registrele de mai sus + I/O).
- Recitire automată a parametrilor: la ~15 s după pornire și la fiecare 60 s (interval).
- ELIMINAT: switch „Mod Peak (Putere maximă)”, numerele vechi „Viteză Deschidere/Închidere/
  Forță Motor” (0x90–0x92), global l1_state, entitățile „L1/L2 citit din centrală”.
- ELIMINAT: comentariul cu SSID/parola WiFi în clar.
- Notă: ESP-ul nu mai scrie nimic în centrală la boot (restore_mode/optimistic eliminate).
 
 
5. CONFIGURAȚIE HOME ASSISTANT (nu ține de repo, pentru referință)
------------------------------------------------------------------
- Zona „Apropiere Poartă” 275 m → 290 m; senzorii Bayesian aliniați la 290 m (poarta.yaml).
- V10 (zona de apropiere): L1/L2 oprite înainte de Deschide&Blochează, verificate la 5 s cât
  poarta stă deschisă (90 s), repornite după Deblochează&Închide cu verificare la 30 s.
- NOU „Poartă Nice: Verificare stare după restart” (event ha_ready): L1/L2, poartă rămasă
  deschisă, stare blocare, placă indisponibilă (notificare cu confirmare, repetată la 2 min).
- NOU „Poartă Nice: Asigură L1/L2 la deschidere” (>40% deschidere, ignoră valoarea falsă de la
  boot-ul ESP, nu rulează cât V10 e activ).
- poarta.yaml: eliminate entitățile MQTT vechi „Poarta Nice Robus 600” și „Stare Blocare Poarta”.
- Dashboard Poarta: reorganizat (Control / Setări centrală / Diagnostic).
- (01.12) Dashboard: adăugate „Telecomandă apăsată” și „Telecomandă – ultimul buton”; „INF_IO brut” scos
  de pe dashboard (entitatea rămâne în ESPHome pentru diagnoză).
 
 
6. STATUS TESTARE
-----------------
- Citire/scriere parametri: TESTAT pe ROBUSR10 (toate registrele din secțiunea 2).
- Fotocelulă: TEST EȘUAT cu maparea bidiwifi (27.11). Bitul 0x08 din 0xD1 octetul 4, considerat inițial
  fotocelula, s-a dovedit a fi lampa/direcția (clipește cu pre-flash-ul; nicio schimbare la trecere cu
  poarta deschisă nici la citire la 0,3 s). Detecțiile din 27 și 30.11 au fost pre-flash-ul. ANULAT.
- Fotocelulă din 0x88: TESTAT (29.11–01.12, ~9 treceri) – instant la închidere (cu inversare) și la deschidere.
- Fotocelulă cu poarta oprită deschisă (dedusă din pre-flash L2): TESTAT 02.12 07:01 – pre-flash după 17,1 s
  (pauză 30 s) → „passage while open inferred”, senzor ON 2 s, apoi închidere normală.
- Telecomandă: TESTAT 02.12 (apăsare 01.80 / eliberare 00.00).
- Poziție din encoder: TESTAT 02.12 (deschidere, închidere, oprire din telecomandă la 74% → stare 0x10).
- Poziții parțiale: TESTAT 02.12 11:05 – 25% → 25,4%, 75% → 74,3%; închidere automată după 30 s în ambele cazuri.
- STOP din HA + repornire ESP: TESTAT 02.12 09:36 – oprită la 52% (0x88/0x19 fără inversare), salvată,
  restaurată după repornire (centrala: 0x01), apoi închidere normală din HA.
- Watchdog și auto-învățare: TESTAT (durata de închidere reparată la 26,4 s; deschidere învățată 24,9 s,
  abatere 5% → neschimbată).
- Semnificația valorii 0x8A (L3 mod = 32) – neconfirmată.
 
 
7. TEXT SCURT PENTRU NOTIFICAREA DE UPDATE
------------------------------------------
Update poartă Nice (Robus): corectată harta registrelor de configurare (L2, L3, standby,
pauză, pre-flash, viteză, forță scriau în registre greșite). Toate setările se citesc acum din
centrală și nu se mai rescriu la pornirea ESP-ului. Adăugate: viteză/forță/încetinire pe
registrele corecte, timp de așteptare L3, citire generică a parametrilor, buton de diagnoză și
senzor de fotocelulă (din mesajele centralei), senzori de telecomandă. Eliminate: „Mod Peak” și vechile numere de viteză/forță.
ATENȚIE: după update, verificați L2, pauza și forța în HA – valorile vechi pot să fi fost
alterate de harta greșită.

