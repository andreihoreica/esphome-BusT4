#include "cover.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include <cmath>
#include <string>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cinttypes>
#include <vector>

namespace esphome::bus_t4 {

static const char *TAG = "bus_t4.cover";

// Compat ESPHome 2026.11+: format_hex_pretty() care returna std::string a fost eliminat din core.
// Helper local, folosit doar pentru log-uri.
static std::string format_hex_pretty(const uint8_t *data, size_t len) {
  std::string out;
  out.reserve(len * 3);
  char buf[4];
  for (size_t i = 0; i < len; i++) {
    snprintf(buf, sizeof(buf), i ? ".%02X" : "%02X", data[i]);
    out += buf;
  }
  return out;
}
static inline std::string format_hex_pretty(const std::vector<uint8_t> &v) {
  return format_hex_pretty(v.data(), v.size());
}

cover::CoverTraits BusT4Cover::get_traits() {
  auto traits = cover::CoverTraits();
  traits.set_is_assumed_state(false);  // We track actual state now
  traits.set_supports_position(true);
  traits.set_supports_tilt(false);
  traits.set_supports_toggle(false);
  traits.set_supports_stop(true);
  return traits;
}

void BusT4Cover::setup() {
  for (auto &v : config_cache_) v = -1;
  // Initialize with unknown position
  this->position = cover::COVER_OPEN;
  this->current_operation = cover::COVER_OPERATION_IDLE;

  // Load learned durations from flash
  load_learned_durations();
  // Ultima pozitie salvata (poarta poate fi oprita la jumatate cand ESP-ul reporneste)
  load_saved_position();

  // Telecomanda: stare initiala in loc de "Unknown" (ultimul buton e pastrat in flash)
  remote_pref_ = global_preferences->make_preference<uint32_t>(fnv1_hash("bus_t4_cover_remote"));
  if (remote_pressed_sensor_ != nullptr) remote_pressed_sensor_->publish_state(false);
  if (remote_button_sensor_ != nullptr) {
    uint32_t v = 0;
    if (remote_pref_.load(&v) && (v & 0xFF000000u) == 0x52000000u) {
      last_remote_button_[0] = (v >> 8) & 0xFF;
      last_remote_button_[1] = v & 0xFF;
      char buf[16];
      snprintf(buf, sizeof(buf), "%02X.%02X", last_remote_button_[0], last_remote_button_[1]);
      remote_button_sensor_->publish_state(buf);
    } else {
      remote_button_sensor_->publish_state("-");
    }
  }
}

void BusT4Cover::loop() {
  uint32_t now = millis();

  // Initialization state machine with exponential backoff
  // Step 0 (discovery) uses longer intervals to avoid flooding the bus
  // Other steps use shorter intervals since we're talking to a known device
  if (!init_ok_) {
    uint32_t retry_interval = (init_step_ == 0) ? get_discovery_interval() : 500;
    if (now - last_init_attempt_ > retry_interval) {
      last_init_attempt_ = now;
      init_device();
    }
  }

  // Periodic status refresh every 15 seconds
  // This helps recover from missed packets and keeps state in sync
  if (init_ok_ && (now - last_status_refresh_ > 15000)) {
    last_status_refresh_ = now;

    // If idle, request current status
    if (current_operation == cover::COVER_OPERATION_IDLE) {
      ESP_LOGV(TAG, "Periodic status refresh");
      request_status();
      // Also request position if we have encoder support
      if (has_encoder_ && !is_robus_) {
        request_position();
      }
    }
  }

  save_position_if_needed(now);

  // Siguranta: daca eliberarea tastei nu ajunge, senzorul telecomenzii revine dupa 3 s
  if (remote_pressed_sensor_ != nullptr && remote_pressed_sensor_->state &&
      millis() - remote_press_time_ > 3000) {
    remote_pressed_sensor_->publish_state(false);
  }

  // Siguranta: un eveniment 0x88 fara pereche (eliberare pierduta) se stinge dupa 20 s
  if (photo_event_active_ && photo_pulse_until_ != 0 && (int32_t) (millis() - photo_pulse_until_) >= 0) {
    photo_event_active_ = false;
    photo_pulse_until_ = 0;
    if (photocell_sensor_ != nullptr) photocell_sensor_->publish_state(false);
  }
  if (photo_event_active_ && millis() - photo_event_time_ > 20000) {
    photo_event_active_ = false;
    ESP_LOGW(TAG, "Photocell event timed out without clear (20 s), resetting");
    if (photocell_sensor_ != nullptr) photocell_sensor_->publish_state(false);
  }

  // 0x88 fara inversare = poarta oprita (comanda STOP); centrala nu trimite alt mesaj de stare
  if (photo_pending_time_ != 0 && now - photo_pending_time_ > 800) {
    uint32_t t_stop = photo_pending_time_;
    photo_pending_time_ = 0;
    ESP_LOGI(TAG, "0x88 (0x%02X) without reversal: gate stopped", photo_pending_ctx_);
    if (current_operation != cover::COVER_OPERATION_IDLE) {
      bool was_opening = current_operation == cover::COVER_OPERATION_OPENING;
      // Ultimul pachet de encoder e cu pana la 1 s inainte de oprire: extrapolam pana la momentul 0x88
      if (has_encoder_ && encoder_speed_ > 0.0f && movement_start_time_ != 0 &&
          (int32_t) (last_encoder_update_ - movement_start_time_) >= 0 &&
          (int32_t) (t_stop - last_encoder_update_) >= 0 && t_stop - last_encoder_update_ < 1500) {
        float dt = (t_stop - last_encoder_update_) / 1000.0f;
        float p = encoder_position_ + (was_opening ? 1.0f : -1.0f) * encoder_speed_ * dt;
        this->position = std::max(0.01f, std::min(0.99f, p));
      }
      // Pozitie partiala la deschidere cu L1 activ: centrala nu inchide singura dupa o oprire de pe bus,
      // deci ESP-ul trimite INCHIDE dupa pauza (anulat de orice alta comanda sau miscare)
      if (target_reported_ >= 0.0f && was_opening && get_config_value(0x80) == 1) {
        int16_t pause_s = get_config_value(0x81);
        if (pause_s <= 0) pause_s = 30;
        partial_close_at_ = now + (uint32_t) pause_s * 1000;
        if (partial_close_at_ == 0) partial_close_at_ = 1;
        ESP_LOGI(TAG, "L1 on: closing from partial position in %d s", pause_s);
      }
      cancel_learning();
      last_operation_ = current_operation;
      current_operation = cover::COVER_OPERATION_IDLE;
      target_position_ = -1.0f;
      movement_start_time_ = 0;
      ESP_LOGI(TAG, "Stopped at %.0f%% (encoder %d)", this->position * 100, pos_current_);
      if (target_reported_ >= 0.0f) {
        ESP_LOGI(TAG, "Partial target %.0f%% -> stopped at %.1f%%", target_reported_ * 100, this->position * 100);
        target_reported_ = -1.0f;
      }
      publish_state_if_changed();
    }
    request_status_confirmation();
  }

  // Encoderul trimite pozitia la ~1 s cat motorul merge; daca tace > 2,5 s, motorul s-a oprit
  // fara mesaj de stare -> cerem starea (la cel mult 3 s)
  if (init_ok_ && current_operation != cover::COVER_OPERATION_IDLE && has_encoder_ && movement_start_time_ > 0 &&
      last_encoder_update_ != 0 && (int32_t) (last_encoder_update_ - movement_start_time_) >= 0 &&
      now - last_encoder_update_ > 2500 && now - last_overrun_check_ >= 3000) {
    last_overrun_check_ = now;
    ESP_LOGW(TAG, "No encoder update for %u ms while moving; requesting status",
             (unsigned) (now - last_encoder_update_));
    request_status_confirmation();
  }

  // Travel overrun watchdog: daca mesajul de sfarsit de cursa s-a pierdut, cover-ul ramane
  // "opening"/"closing" la nesfarsit si nu se mai citeste nimic (Robus nu e interogat in miscare).
  // Dupa durata estimata + 3 s motorul sigur s-a oprit, deci cerem starea reala (la 3 s).
  bool travel_overrun = false;
  if (init_ok_ && movement_start_time_ > 0 && current_operation != cover::COVER_OPERATION_IDLE) {
    uint32_t expected = current_operation == cover::COVER_OPERATION_OPENING ? open_duration_ : close_duration_;
    if (now - movement_start_time_ > expected + 3000) {
      travel_overrun = true;
      if (now - last_overrun_check_ >= 3000) {
        last_overrun_check_ = now;
        ESP_LOGW(TAG, "Travel time exceeded (%u ms) without end-of-travel message; requesting status",
                 (unsigned) (now - movement_start_time_));
        request_status_confirmation();
      }
    }
  }

  // Periodic I/O polling (photocell) - only if a photocell sensor is configured
  if (init_ok_ && (photocell_sensor_ != nullptr || io_raw_sensor_ != nullptr)) {
    bool moving = current_operation != cover::COVER_OPERATION_IDLE && !travel_overrun;
    bool closed = this->position <= CLOSED_POSITION_THRESHOLD;
    // Poarta oprita deschisa: centrala nu anunta fotocelula (0x88), doar bitul 0x08 o arata,
    // iar o trecere pe jos dureaza sub 1 s -> citim mai des (io_poll_interval_open)
    uint32_t interval = closed ? io_poll_interval_closed_ : (moving ? io_poll_interval_ : io_poll_interval_open_);
    bool allowed = !moving || io_poll_while_moving_ || !is_robus_;
    if (allowed && (now - last_io_poll_ >= interval)) {
      last_io_poll_ = now;
      send_info_request(FOR_CU, INF_IO);
    }
  }

  // Periodic readback of L1/L2 from the control unit (only when idle)
  if (init_ok_ && (auto_close_state_sensor_ != nullptr || photo_close_state_sensor_ != nullptr) &&
      current_operation == cover::COVER_OPERATION_IDLE &&
      (last_config_readback_ == 0 || now - last_config_readback_ >= config_readback_interval_)) {
    last_config_readback_ = now;
    if (auto_close_state_sensor_ != nullptr) request_config(auto_close_register_);
    if (photo_close_state_sensor_ != nullptr) request_config(photo_close_register_);
  }

  // Time-based position tracking during movement
  if (movement_start_time_ > 0 && current_operation != cover::COVER_OPERATION_IDLE) {
    uint32_t elapsed = now - movement_start_time_;
    float base = position_at_start_;
    // Daca encoderul a raportat in miscarea curenta, extrapolam de la ultima pozitie reala
    // (evita un salt inapoi la estimarea pe timp daca se pierde un pachet 0x40)
    if (has_encoder_ && last_encoder_update_ != 0 && (int32_t) (last_encoder_update_ - movement_start_time_) >= 0) {
      elapsed = now - last_encoder_update_;
      base = encoder_position_;
    }
    float new_position = base;

    if (current_operation == cover::COVER_OPERATION_OPENING) {
      // Opening: position increases from start position toward 1.0
      float travel = (float)elapsed / (float)open_duration_;
      new_position = base + travel;
      if (new_position > 1.0f) new_position = 1.0f;
    } else if (current_operation == cover::COVER_OPERATION_CLOSING) {
      // Closing: position decreases from start position toward 0.0
      float travel = (float)elapsed / (float)close_duration_;
      new_position = base - travel;
      if (new_position < 0.0f) new_position = 0.0f;
    }

    // Only use time-based position if we don't have recent encoder data
    // Encoder data is more accurate, so prioritize it when available
    bool use_time_based = true;
    if (has_encoder_ && (now - last_encoder_update_ < 2000)) {
      // We have recent encoder data, don't override with time-based estimate
      use_time_based = false;
    }

    if (use_time_based) {
      this->position = new_position;
    }

    // Rate-limit position publishing
    if (now - last_position_publish_ >= position_report_interval_) {
      last_position_publish_ = now;
      publish_state_if_changed();
    }

    // Poll encoder position during movement (for devices that support it)
    // Robus devices don't support position queries during movement
    if (!is_robus_ && init_ok_) {
      if (now - last_position_update_ >= position_report_interval_) {
        last_position_update_ = now;
        request_position();
      }
    }

    // Pozitie partiala: encoderul vine doar la 1 s, deci estimam pozitia acum (viteza masurata din
    // encoder) plus TARGET_STOP_LEAD_MS cat dureaza comanda + franarea, si oprim cand estimarea atinge tinta
    if (target_position_ >= 0.0f) {
      bool opening = current_operation == cover::COVER_OPERATION_OPENING;
      float est;
      bool enc_now = has_encoder_ && last_encoder_update_ != 0 &&
                     (int32_t) (last_encoder_update_ - movement_start_time_) >= 0 && encoder_speed_ > 0.0f;
      if (enc_now) {
        float dt = (now - last_encoder_update_ + TARGET_STOP_LEAD_MS) / 1000.0f;
        est = encoder_position_ + (opening ? 1.0f : -1.0f) * encoder_speed_ * dt;
      } else {
        uint32_t dur = opening ? open_duration_ : close_duration_;
        est = new_position + (opening ? 1.0f : -1.0f) * (float) TARGET_STOP_LEAD_MS / (float) dur;
      }
      if ((opening && est >= target_position_) || (!opening && est <= target_position_)) {
        stop_at_target_(opening, est);
      }
    }
  }

  // Inchidere automata dupa pozitie partiala (vezi mai sus)
  if (partial_close_at_ != 0) {
    if (current_operation != cover::COVER_OPERATION_IDLE) {
      partial_close_at_ = 0;  // poarta a pornit din alt motiv
    } else if ((int32_t) (now - partial_close_at_) >= 0) {
      partial_close_at_ = 0;
      ESP_LOGI(TAG, "Partial-open pause elapsed: closing");
      send_cmd(CMD_CLOSE);
    }
  }

  // Tinta partiala ramasa fara miscare (comanda ignorata de centrala) -> renuntam dupa 10 s
  if (target_position_ >= 0.0f && current_operation == cover::COVER_OPERATION_IDLE &&
      now - target_set_time_ > 10000) {
    ESP_LOGW(TAG, "Target %.0f%% dropped: gate did not start moving", target_position_ * 100);
    target_position_ = -1.0f;
  }
}

// La deschidere oprim cu Pas-cu-Pas (SBS), ca la telecomanda: centrala raporteaza "partial deschisa"
// (0x10), iar L1 inchide poarta dupa pauza. La inchidere folosim STOP (SBS ar putea redeschide).
void BusT4Cover::stop_at_target_(bool opening, float estimated) {
  ESP_LOGI(TAG, "Target %.0f%%: stopping at estimated %.1f%% (encoder %d, speed %.1f%%/s) with %s",
           target_position_ * 100, estimated * 100, pos_current_, encoder_speed_ * 100,
           opening ? "SBS" : "STOP");
  target_reported_ = target_position_;
  target_position_ = -1.0f;
  send_cmd(opening ? CMD_STEP : CMD_STOP);
}

void BusT4Cover::dump_config() {
  LOG_COVER("", "Bus T4 Cover", this);
  ESP_LOGCONFIG(TAG, "  Initialized: %s", init_ok_ ? "Yes" : "No");
  ESP_LOGCONFIG(TAG, "  Auto-learn timing: %s", auto_learn_timing_ ? "Yes" : "No");
  ESP_LOGCONFIG(TAG, "  Open duration: %.1fs", open_duration_ / 1000.0f);
  ESP_LOGCONFIG(TAG, "  Close duration: %.1fs", close_duration_ / 1000.0f);
  if (init_ok_) {
    const char *type_str = "Unknown";
    switch (motor_type_) {
      case MOTOR_SLIDING: type_str = "Sliding"; break;
      case MOTOR_SECTIONAL: type_str = "Sectional"; break;
      case MOTOR_SWING: type_str = "Swing"; break;
      case MOTOR_BARRIER: type_str = "Barrier"; break;
      case MOTOR_UPANDOVER: type_str = "Up-and-over"; break;
    }
    ESP_LOGCONFIG(TAG, "  Motor type: %s", type_str);
    ESP_LOGCONFIG(TAG, "  Position range: %d - %d", pos_min_, pos_max_);

    // Device identification
    if (!manufacturer_.empty()) {
      ESP_LOGCONFIG(TAG, "  Manufacturer: %s", manufacturer_.c_str());
    }
    if (!product_name_.empty()) {
      ESP_LOGCONFIG(TAG, "  Product: %s", product_name_.c_str());
    }
    if (!firmware_version_.empty()) {
      ESP_LOGCONFIG(TAG, "  Firmware: %s", firmware_version_.c_str());
    }

    // Device-specific modes
    if (is_walky_) {
      ESP_LOGCONFIG(TAG, "  Mode: Walky (1-byte position)");
    }
    if (is_robus_) {
      ESP_LOGCONFIG(TAG, "  Mode: Robus (no position query during movement)");
    }

    // Position tracking mode
    if (has_encoder_) {
      ESP_LOGCONFIG(TAG, "  Position source: Encoder (primary)");
    } else if (is_robus_) {
      ESP_LOGCONFIG(TAG, "  Position source: Encoder broadcasts (0x40) while moving, time-based fallback");
    } else {
      ESP_LOGCONFIG(TAG, "  Position source: Time-based estimation");
    }

    // OXI receiver info
    if (has_oxi_) {
      ESP_LOGCONFIG(TAG, "  OXI Address: 0x%02X.%02X", oxi_address_.address, oxi_address_.endpoint);
      if (!oxi_product_.empty()) {
        ESP_LOGCONFIG(TAG, "  OXI Product: %s", oxi_product_.c_str());
      }
      if (!oxi_firmware_.empty()) {
        ESP_LOGCONFIG(TAG, "  OXI Firmware: %s", oxi_firmware_.c_str());
      }
    }
  }
}

void BusT4Cover::control(const cover::CoverCall &call) {
  partial_close_at_ = 0;  // orice comanda din HA anuleaza inchiderea programata
  if (call.get_stop()) {
    target_position_ = -1.0f;
    ESP_LOGD(TAG, "Stopping cover");
    send_cmd(CMD_STOP);
    return;
  }

  if (call.get_position().has_value()) {
    float pos = *call.get_position();

    if (pos == cover::COVER_OPEN || pos == cover::COVER_CLOSED) target_position_ = -1.0f;
    if (pos == cover::COVER_OPEN) {
      if (current_operation != cover::COVER_OPERATION_OPENING) {
        ESP_LOGD(TAG, "Opening cover");
        send_cmd(CMD_OPEN);
      }
    } else if (pos == cover::COVER_CLOSED) {
      if (current_operation != cover::COVER_OPERATION_CLOSING) {
        ESP_LOGD(TAG, "Closing cover");
        send_cmd(CMD_CLOSE);
      }
    } else {
      // Pozitie partiala: pornim in directia potrivita, iar loop() opreste poarta la tinta
      if (std::fabs(pos - this->position) < 0.03f && current_operation == cover::COVER_OPERATION_IDLE) {
        ESP_LOGI(TAG, "Already at %.0f%% (target %.0f%%), nothing to do", this->position * 100, pos * 100);
        return;
      }
      target_position_ = pos;
      target_set_time_ = millis();
      if (pos > this->position) {
        if (current_operation != cover::COVER_OPERATION_OPENING) {
          ESP_LOGD(TAG, "Opening cover to %.0f%%", pos * 100);
          send_cmd(CMD_OPEN);
        }
      } else {
        if (current_operation != cover::COVER_OPERATION_CLOSING) {
          ESP_LOGD(TAG, "Closing cover to %.0f%%", pos * 100);
          send_cmd(CMD_CLOSE);
        }
      }
    }
  }
}

void BusT4Cover::on_packet(const T4Packet &packet) {
  // Check if this is an OXI receiver packet (remote control)
  // These packets have target FOR_OXI (0x0A) in byte 9
  if (packet.size >= 14 && packet.data[9] == FOR_OXI) {
    parse_oxi_packet(packet);
    return;
  }

  // Telecomanda (receptor OXI): la apasare trimite broadcast DEP 00.FF <- OXI, device 0x0A,
  // comanda 0x81, date [buton][0x80]; la eliberare [00][00] (verificat 01.12 pe ROBUSR10 + OXILR)
  if (has_oxi_ && packet.header.from == oxi_address_ && packet.header.protocol == DEP &&
      packet.size >= 12 && packet.data[7] == 0x0A && packet.data[8] == 0x81) {
    uint8_t button = packet.data[9];
    uint8_t extra = packet.data[10];
    bool pressed = button != 0x00;
    ESP_LOGI(TAG, "Remote %s (button 0x%02X, data 0x%02X)", pressed ? "PRESSED" : "released", button, extra);
    if (pressed) {
      remote_press_time_ = millis();
      partial_close_at_ = 0;  // telecomanda are prioritate fata de inchiderea programata
      if (remote_button_sensor_ != nullptr) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%02X.%02X", button, extra);
        remote_button_sensor_->publish_state(buf);
        if (button != last_remote_button_[0] || extra != last_remote_button_[1]) {
          last_remote_button_[0] = button;
          last_remote_button_[1] = extra;
          uint32_t v = 0x52000000u | (button << 8) | extra;  // 'R' = valid
          remote_pref_.save(&v);
        }
      }
    }
    if (remote_pressed_sensor_ != nullptr) remote_pressed_sensor_->publish_state(pressed);
    return;
  }

  // During initialization, accept packets from any source (for device discovery)
  // After init, only process packets from our target controller
  if (init_ok_ && packet.header.from != target_address_) {
    return;
  }

  ESP_LOGV(TAG, "Received packet from 0x%02X.%02X, protocol=%d",
           packet.header.from.address, packet.header.from.endpoint, packet.header.protocol);

  if (packet.header.protocol == DEP) {
    parse_dep_packet(packet);
  } else if (packet.header.protocol == DMP) {
    parse_dmp_packet(packet);
  }
}

void BusT4Cover::parse_dep_packet(const T4Packet &packet) {
  // DEP packets contain command responses and status updates
  // Structure after header: [device] [command] [status/data...]
  // Data layout:
  //   data[7] = device
  //   data[8] = command
  //   data[9+] = payload

  if (packet.size < 10) return;

  uint8_t device = packet.message.device;
  uint8_t command = packet.message.command;

  ESP_LOGD(TAG, "DEP packet: device=0x%02X, command=0x%02X, size=%d", device, command, packet.size);
  ESP_LOGV(TAG, "DEP raw: %02X %02X %02X %02X %02X %02X",
           packet.data[7], packet.data[8], packet.data[9], packet.data[10],
           packet.data[11], packet.data[12]);

  // DEP payload starts at data[9]
  const uint8_t DEP_DATA_OFFSET = 9;

  // Robus (verificat 27.11-02.12): in miscare centrala trimite la ~1 s pozitia reala din encoder:
  //   04.40.DD.HH.LL  DD = 0x02 deschidere / 0x03 inchidere, HHLL = encoder (0 inchis .. ~4550 deschis).
  // Continua corect si dupa inversare; nu vine cu poarta oprita.
  if (command == 0x40 && device == 0x04 && packet.size >= 12) {
    uint8_t dir = packet.data[DEP_DATA_OFFSET];
    uint16_t enc = (packet.data[DEP_DATA_OFFSET + 1] << 8) | packet.data[DEP_DATA_OFFSET + 2];
    if ((dir == 0x02 || dir == 0x03) && enc <= pos_max_ + 200) {
      if (current_operation == cover::COVER_OPERATION_IDLE) {
        // Mesajul de pornire (0x83/0x84) s-a pierdut: preluam directia din encoder
        current_operation = (dir == 0x02) ? cover::COVER_OPERATION_OPENING : cover::COVER_OPERATION_CLOSING;
        if (movement_start_time_ == 0) {
          movement_start_time_ = millis();
          position_at_start_ = this->position;
        }
        ESP_LOGW(TAG, "Movement detected from encoder (%s) without start message",
                 dir == 0x02 ? "opening" : "closing");
      }
      update_position(enc);
      publish_state_if_changed();
    }
    return;
  }

  // Check for RUN command responses (command byte may have 0x80 subtracted)
  if (command == RUN || command == (RUN - 0x80) || command == OP_STOP || command == OP_OPEN || command == OP_CLOSE) {
    uint8_t status = packet.data[DEP_DATA_OFFSET];

    ESP_LOGD(TAG, "RUN/Command response: status=0x%02X", status);

    // Robus + PHW/IBW (verificat pe 9 treceri, 01.12): centrala trimite 0x88 la interventia
    // fotocelulei in miscare; octetul urmator:
    //   != 0x00 (0x0A, 0x19 vazute in inchidere) = fascicul INTRERUPT, urmat de inversare (0x83);
    //   0x00 = fascicul ELIBERAT (sau trecere in deschidere, singurul mesaj -> impuls scurt).
    // Eliberarea nu vine mereu, deci INTRERUPT tine max 3 s daca nu vine CLEAR.
    // Cu poarta oprita deschisa centrala nu trimite nimic; o trecere se vede doar indirect: L2
    // porneste pre-flash-ul (0x85) mult inainte de sfarsitul pauzei -> impuls "dedus".
    // 0x88 cu context != 0 apare si la o comanda STOP (verificat 02.12: STOP din HA -> 0x88/0x19, fara
    // alt mesaj de stare, motorul se opreste). Diferenta: la fotocelula urmeaza IMEDIAT inversarea
    // (0x83/0x84 in ~50 ms). Deci asteptam: inversare in 800 ms = fotocelula, altfel = oprire.
    if (status == 0x88 && packet.data[DEP_DATA_OFFSET + 1] != 0x00) {
      photo_pending_ctx_ = packet.data[DEP_DATA_OFFSET + 1];
      photo_pending_time_ = millis();
      if (photo_pending_time_ == 0) photo_pending_time_ = 1;
      ESP_LOGD(TAG, "0x88 (0x%02X): waiting for reversal (photocell) or nothing (stop)", photo_pending_ctx_);
    } else if (photo_pending_time_ != 0 && (status == STA_OPENING_ALT || status == STA_CLOSING_ALT)) {
      ESP_LOGI(TAG, "Photocell 0x88 (0x%02X): INTERRUPTED (reversal 0x%02X after %u ms)", photo_pending_ctx_, status,
               (unsigned) (millis() - photo_pending_time_));
      photo_pending_time_ = 0;
      if (photocell_active_low_ && photocell_sensor_ != nullptr) {
        photo_event_active_ = true;
        photo_event_time_ = millis();
        photo_pulse_until_ = photo_event_time_ + 3000;
        photo_seen_this_cycle_ = true;
        photocell_sensor_->publish_state(true);
      }
    }
    if (photocell_active_low_ && photocell_sensor_ != nullptr) {
      uint32_t t = millis();
      if (status == 0x88) {
        uint8_t ctx = packet.data[DEP_DATA_OFFSET + 1];
        photo_event_time_ = t;
        if (ctx != 0x00) {
          // decis mai sus / in loop (fotocelula daca urmeaza inversarea, altfel oprire)
        } else if (photo_event_active_) {
          photo_seen_this_cycle_ = true;
          photo_event_active_ = false;
          photo_pulse_until_ = 0;
          ESP_LOGI(TAG, "Photocell 0x88: CLEAR");
        } else {
          photo_seen_this_cycle_ = true;
          photo_event_active_ = true;
          photo_pulse_until_ = t + 1500;
          ESP_LOGI(TAG, "Photocell 0x88: passage during opening (pulse)");
        }
        if (ctx == 0x00) photocell_sensor_->publish_state(photo_event_active_);
      } else if (status == 0x85 && !photo_event_active_ && open_since_ != 0 && !photo_seen_this_cycle_) {
        int16_t pause_s = get_config_value(0x81);
        uint32_t open_for = t - open_since_;
        if (pause_s > 8 && open_for + 4000 < (uint32_t) pause_s * 1000) {
          photo_event_active_ = true;
          photo_event_time_ = t;
          photo_pulse_until_ = t + 2000;
          ESP_LOGI(TAG, "Photocell: passage while open inferred (pre-flash after %.1fs, pause %ds)",
                   open_for / 1000.0f, pause_s);
          photocell_sensor_->publish_state(true);
        }
      } else if ((status == 0x84 || status == 0x85) && photo_event_active_ && photo_pulse_until_ == 0) {
        photo_event_active_ = false;
        ESP_LOGI(TAG, "Photocell: CLEAR (controller status 0x%02X)", status);
        photocell_sensor_->publish_state(false);
      }
    }
    if (status == STA_OPENED || status == STA_CLOSED) {
      position_known_ = true;
      position_restored_ = false;
    }
    if (status == STA_OPENED) {
      open_since_ = millis();
    } else if (status != 0x85 && status != 0x88) {
      open_since_ = 0;  // orice miscare sau inchidere anuleaza "deschisa de la"
    }
    if (status == STA_CLOSED) {
      photo_event_active_ = false;
      photo_pulse_until_ = 0;
      photo_seen_this_cycle_ = false;
    }

    // Parse operation status
    switch (status) {
      case STA_OPENING:
      case STA_OPENING_ALT:  // Alternate code used by Road 400 and others
        ESP_LOGI(TAG, "Gate opening");
        if (current_operation != cover::COVER_OPERATION_OPENING) {
          // Inversare (inchidere -> deschidere): cursa nu mai e completa, nu se invata
          if (learning_close_) cancel_learning();
          movement_start_time_ = millis();
          position_at_start_ = this->position;
          // Start learning only if opening from a confirmed full close (gate was idle)
          if (auto_learn_timing_ && current_operation == cover::COVER_OPERATION_IDLE &&
              this->position <= CLOSED_POSITION_THRESHOLD) {
            start_learning_open();
          }
        }
        current_operation = cover::COVER_OPERATION_OPENING;
        break;

      case STA_CLOSING:
      case STA_CLOSING_ALT:  // Alternate code used by Road 400 and others
        ESP_LOGI(TAG, "Gate closing");
        if (current_operation != cover::COVER_OPERATION_CLOSING) {
          // Inversare (deschidere -> inchidere): cursa nu mai e completa, nu se invata
          if (learning_open_) cancel_learning();
          movement_start_time_ = millis();
          position_at_start_ = this->position;
          // Start learning only if closing from a confirmed full open (gate was idle)
          if (auto_learn_timing_ && current_operation == cover::COVER_OPERATION_IDLE &&
              this->position >= (1.0f - CLOSED_POSITION_THRESHOLD)) {
            start_learning_close();
          }
        }
        current_operation = cover::COVER_OPERATION_CLOSING;
        break;

      case STA_OPENED:
        ESP_LOGI(TAG, "Gate fully open");
        // Finish learning open duration if we were learning
        if (learning_open_) {
          finish_learning_open();
        }
        cancel_learning();  // Cancel any other learning
        current_operation = cover::COVER_OPERATION_IDLE;
        this->position = cover::COVER_OPEN;
        target_position_ = -1.0f;
        movement_start_time_ = 0;
        break;

      case STA_CLOSED:
        ESP_LOGI(TAG, "Gate fully closed");
        // Finish learning close duration if we were learning
        if (learning_close_) {
          finish_learning_close();
        }
        cancel_learning();  // Cancel any other learning
        current_operation = cover::COVER_OPERATION_IDLE;
        this->position = cover::COVER_CLOSED;
        target_position_ = -1.0f;
        movement_start_time_ = 0;
        break;

      case STA_STOPPED:
      case OP_STOPPED:
        ESP_LOGI(TAG, "Gate stopped (mid-movement)");
        cancel_learning();  // Stopped mid-movement, can't learn
        last_operation_ = current_operation;
        current_operation = cover::COVER_OPERATION_IDLE;
        target_position_ = -1.0f;
        movement_start_time_ = 0;
        // Don't trust time-based position at endpoints - it may have "completed" falsely
        // Clamp to mid-range until confirmation (not needed with recent real encoder data)
        if (has_encoder_ && millis() - last_encoder_update_ < 3000) {
          ESP_LOGI(TAG, "Stopped at encoder position %d (%.0f%%)", pos_current_, this->position * 100);
        } else if (this->position <= 0.02f) {
          this->position = 0.05f;  // Show as slightly open until confirmed
          ESP_LOGD(TAG, "Position clamped from 0%% to 5%% pending confirmation");
        } else if (this->position >= 0.98f) {
          this->position = 0.95f;  // Show as slightly closed until confirmed
          ESP_LOGD(TAG, "Position clamped from 100%% to 95%% pending confirmation");
        }
        // Request actual status to confirm position
        request_status_confirmation();
        break;  // Publish now with clamped position, update when confirmed

      case STA_ENDTIME:
        ESP_LOGI(TAG, "Gate operation ended (timeout)");
        cancel_learning();  // Timeout, can't learn
        last_operation_ = current_operation;
        current_operation = cover::COVER_OPERATION_IDLE;
        target_position_ = -1.0f;
        movement_start_time_ = 0;
        // Don't trust time-based position at endpoints (unless the encoder reported recently)
        if (has_encoder_ && millis() - last_encoder_update_ < 3000) {
          // real position already known
        } else if (this->position <= 0.02f) {
          this->position = 0.05f;
        } else if (this->position >= 0.98f) {
          this->position = 0.95f;
        }
        // Request actual status to confirm position
        request_status_confirmation();
        break;  // Publish now with clamped position, update when confirmed

      case STA_PART_OPENED:
        ESP_LOGI(TAG, "Gate partially open");
        if (target_reported_ >= 0.0f) {
          ESP_LOGI(TAG, "Partial target %.0f%% -> stopped at %.1f%% (encoder %d)", target_reported_ * 100,
                   this->position * 100, pos_current_);
          target_reported_ = -1.0f;
        }
        cancel_learning();  // Partial movement, can't learn
        current_operation = cover::COVER_OPERATION_IDLE;
        target_position_ = -1.0f;
        movement_start_time_ = 0;
        break;
    }

    publish_state_if_changed();
  }

  // Check for STA (status during movement) packets
  if (command == STA) {
    uint8_t status = packet.data[DEP_DATA_OFFSET];
    uint16_t pos = 0;

    // Position data handling varies by device type
    if (is_walky_) {
      // Walky uses 1-byte position
      if (packet.size >= 11) {
        pos = packet.data[DEP_DATA_OFFSET + 1];
      }
    } else {
      // Standard 2-byte big-endian position
      if (packet.size >= 12) {
        pos = (packet.data[DEP_DATA_OFFSET + 1] << 8) | packet.data[DEP_DATA_OFFSET + 2];
      }
    }

    ESP_LOGD(TAG, "STA packet: status=0x%02X, pos=%d", status, pos);

    switch (status) {
      case STA_OPENING:
      case STA_OPENING_ALT:  // Alternate code used by Road 400 and others
        current_operation = cover::COVER_OPERATION_OPENING;
        break;
      case STA_CLOSING:
      case STA_CLOSING_ALT:  // Alternate code used by Road 400 and others
        current_operation = cover::COVER_OPERATION_CLOSING;
        break;
      case STA_OPENED:
        current_operation = cover::COVER_OPERATION_IDLE;
        this->position = cover::COVER_OPEN;
        break;
      case STA_CLOSED:
        current_operation = cover::COVER_OPERATION_IDLE;
        this->position = cover::COVER_CLOSED;
        break;
      case STA_STOPPED:
        current_operation = cover::COVER_OPERATION_IDLE;
        break;
    }

    if (pos > 0) {
      update_position(pos);
    }
    publish_state_if_changed();
  }
}

void BusT4Cover::parse_dmp_packet(const T4Packet &packet) {
  // DMP packets contain info responses
  // Structure: [device] [command] [flags] [sequence] [status] [data...]

  if (packet.size < 14) return;

  uint8_t device = packet.message.device;
  uint8_t command = packet.message.command;
  uint8_t flags = packet.message.dmp.flags;
  uint8_t sequence = packet.message.dmp.sequence;
  uint8_t status = packet.message.dmp.status;

  ESP_LOGD(TAG, "DMP packet: dev=0x%02X, cmd=0x%02X, flags=0x%02X, seq=%d, status=0x%02X",
           device, command, flags, sequence, status);

  // Log raw data for debugging
  ESP_LOGV(TAG, "DMP raw data: %02X %02X %02X %02X %02X %02X %02X",
           packet.data[8], packet.data[9], packet.data[10], packet.data[11],
           packet.data[12], packet.data[13], packet.data[14]);

  // Check for errors
  if (status != ERR_NONE) {
    ESP_LOGW(TAG, "DMP error: 0x%02X", status);
    return;
  }

  // Only process GET responses (0x19 = complete, 0x18 = incomplete)
  if (flags != RSP_GET_COMPLETE && flags != RSP_GET_INCOMPLETE) {
    ESP_LOGV(TAG, "Ignoring non-GET response: flags=0x%02X", flags);
    return;
  }

  // Handle incomplete responses - request continuation with new offset
  // The sequence byte contains the next offset to request
  if (flags == RSP_GET_INCOMPLETE) {
    ESP_LOGD(TAG, "Incomplete response for cmd=0x%02X, requesting continuation at offset %d",
             command, sequence);
    // Build continuation request with the next offset
    uint8_t cont_msg[5] = { device, command, REQ_GET, sequence, 0x00 };
    T4Packet cont_packet(target_address_, parent_->get_address(), DMP, cont_msg, sizeof(cont_msg));
    write(&cont_packet, 0);
    // Still process the partial data we received
  }

  // Process based on command type
  // DMP payload data starts at data[12] (after header + message header)
  const uint8_t DATA_OFFSET = 12;

  switch (command) {
    case INF_TYPE: {
      // Motor type response
      uint8_t mtype = packet.data[DATA_OFFSET];
      motor_type_ = static_cast<T4MotorType>(mtype);
      ESP_LOGI(TAG, "Motor type: 0x%02X", mtype);
      break;
    }

    case INF_WHO: {
      // Device discovery response
      // First byte of payload is the device type that responded
      uint8_t responder_type = packet.data[DATA_OFFSET];
      ESP_LOGI(TAG, "INF_WHO response: device_type=0x%02X from 0x%02X.%02X",
               responder_type, packet.header.from.address, packet.header.from.endpoint);

      // Accept controller (0x04), endpoint 0x03, OR radio/OXI (0x0A)
      // Some units (MC842) respond as OXI even if they're motor controllers
      if (responder_type == CONTROLLER || packet.header.from.endpoint == 0x03) {
        // Primary motor controller found
        ESP_LOGI(TAG, "Found motor controller at 0x%02X.%02X",
                 packet.header.from.address, packet.header.from.endpoint);
        target_address_ = packet.header.from;
        if (init_step_ == 0) {
          init_step_ = 1;  // Move to next init step
          discovery_attempts_ = 0;  // Reset backoff on success
        }
      } else if (responder_type == RADIO) {
        // OXI receiver - track for info but don't use as motor controller target
        // This matches original behavior: OXI is only for receiving remote control info
        ESP_LOGI(TAG, "Found OXI/RADIO device at 0x%02X.%02X (not using as target)",
                 packet.header.from.address, packet.header.from.endpoint);
        oxi_address_ = packet.header.from;
        has_oxi_ = true;

        // Queue OXI device info queries (async, won't block init)
        init_oxi_device();
        // Don't advance init_step_ - keep waiting for CONTROLLER (0x04)
      }
      break;
    }

    case INF_STATUS: {
      // Gate status response
      uint8_t gate_status = packet.data[DATA_OFFSET];
      ESP_LOGI(TAG, "Gate status: 0x%02X%s", gate_status,
               awaiting_confirmation_ ? " (confirmation)" : "");

      switch (gate_status) {
        case STA_OPENED:
          current_operation = cover::COVER_OPERATION_IDLE;
          this->position = cover::COVER_OPEN;
          position_known_ = true;
          position_restored_ = false;
          if (awaiting_confirmation_) {
            ESP_LOGI(TAG, "Confirmed: gate is fully open");
          }
          break;
        case STA_CLOSED:
          current_operation = cover::COVER_OPERATION_IDLE;
          this->position = cover::COVER_CLOSED;
          position_known_ = true;
          position_restored_ = false;
          if (awaiting_confirmation_) {
            ESP_LOGI(TAG, "Confirmed: gate is fully closed");
          }
          break;
        case STA_OPENING:
          current_operation = cover::COVER_OPERATION_OPENING;
          break;
        case STA_CLOSING:
          current_operation = cover::COVER_OPERATION_CLOSING;
          break;
        case STA_STOPPED:
        case STA_UNKNOWN:
        case STA_PART_OPENED:
          if (current_operation != cover::COVER_OPERATION_IDLE) {
            cancel_learning();
            last_operation_ = current_operation;
            movement_start_time_ = 0;
            target_position_ = -1.0f;
          }
          current_operation = cover::COVER_OPERATION_IDLE;
          if (position_restored_) {
            // Dupa repornire: centrala spune "oprita la mijloc" -> pozitia din flash e valabila,
            // dar nu poate fi un capat de cursa (altfel ar fi raportat deschis/inchis)
            if (this->position <= 0.02f) this->position = 0.05f;
            else if (this->position >= 0.98f) this->position = 0.95f;
            ESP_LOGI(TAG, "Gate stopped mid-travel; using saved position %.0f%% (encoder %d)",
                     this->position * 100, pos_current_);
            position_restored_ = false;
            position_known_ = true;
          }
          if (awaiting_confirmation_) {
            // Gate stopped mid-movement - position is uncertain
            // Keep the time-based estimate but log it
            if (has_encoder_ && millis() - last_encoder_update_ < 3000) {
              ESP_LOGI(TAG, "Gate stopped at encoder position %d (%.0f%%)", pos_current_, this->position * 100);
            } else {
              ESP_LOGW(TAG, "Gate stopped at unknown position (estimated %.0f%%)", this->position * 100);
            }
          }
          break;
      }
      awaiting_confirmation_ = false;
      publish_state_if_changed();
      break;
    }

    case INF_CUR_POS: {
      // Current position response
      // Walky uses 1-byte position, others use 2 bytes big-endian
      uint16_t pos;
      if (is_walky_) {
        pos = packet.data[DATA_OFFSET];
        ESP_LOGD(TAG, "Current position (Walky 1-byte): %d", pos);
      } else {
        pos = (packet.data[DATA_OFFSET] << 8) | packet.data[DATA_OFFSET + 1];
        ESP_LOGD(TAG, "Current position: %d", pos);
      }
      update_position(pos);
      break;
    }

    case INF_POS_MAX: {
      // Open position (2 bytes, big endian)
      uint16_t pos = (packet.data[DATA_OFFSET] << 8) | packet.data[DATA_OFFSET + 1];
      if (pos > 0) {
        pos_max_ = pos;
        ESP_LOGI(TAG, "Open position: %d", pos_max_);
      }
      break;
    }

    case INF_POS_MIN: {
      // Close position (2 bytes, big endian)
      uint16_t pos = (packet.data[DATA_OFFSET] << 8) | packet.data[DATA_OFFSET + 1];
      pos_min_ = pos;
      ESP_LOGI(TAG, "Close position: %d", pos_min_);
      break;
    }

    case INF_MAX_OPN: {
      // Maximum encoder position
      // Walky uses 1-byte, others use 2 bytes big-endian
      uint16_t pos;
      if (is_walky_) {
        pos = packet.data[DATA_OFFSET];
      } else {
        pos = (packet.data[DATA_OFFSET] << 8) | packet.data[DATA_OFFSET + 1];
      }
      ESP_LOGI(TAG, "Max encoder position: %d", pos);
      if (pos > 0) {
        pos_max_ = pos;
      }
      break;
    }

    case INF_IO: {
      // Input/Output state - includes limit switches
      // Limit switch state is at data[16] = DATA_OFFSET + 4
      // This is consistent across most Nice controllers
      const uint8_t IO_LIMIT_OFFSET = DATA_OFFSET + 4;  // = 16

      // Log raw data for debugging
      ESP_LOGD(TAG, "INF_IO raw: %02X %02X %02X %02X %02X",
               packet.data[DATA_OFFSET], packet.data[DATA_OFFSET + 1],
               packet.data[DATA_OFFSET + 2], packet.data[DATA_OFFSET + 3],
               packet.data[DATA_OFFSET + 4]);

      // Log + publish the full payload whenever it changes (for photocell bit identification)
      {
        int plen = (int) packet.size - (int) DATA_OFFSET - 1;  // fara checksum
        if (plen < 0) plen = 0;
        if (plen > 32) plen = 32;
        bool changed = !io_payload_seen_ || plen != last_io_len_;
        for (int i = 0; i < plen && !changed; i++) {
          if (packet.data[DATA_OFFSET + i] != last_io_payload_[i]) changed = true;
        }
        if (changed) {
          std::string hex = format_hex_pretty(&packet.data[DATA_OFFSET], (size_t) plen);
          ESP_LOGI(TAG, "INF_IO changed: %s (len=%d)", hex.c_str(), plen);
          for (int i = 0; i < plen; i++) last_io_payload_[i] = packet.data[DATA_OFFSET + i];
          last_io_len_ = (uint8_t) plen;
          io_payload_seen_ = true;
          if (io_raw_sensor_ != nullptr) io_raw_sensor_->publish_state(hex);
        }
      }

      // Photocell (configurable byte/mask, default = bidiwifi mapping: payload+2, bit 0x04)
      if (photocell_sensor_ != nullptr && packet.size > DATA_OFFSET + photocell_byte_) {
        uint8_t pb = packet.data[DATA_OFFSET + photocell_byte_];
        bool photo = (pb & photocell_mask_) != 0;
        if (photocell_active_low_) {
          // Robus: octetul 4 din 0xD1 NU e fotocelula (0x04/0x08 clipesc cu lampa in miscare si in
          // pre-flash, verificat 01.12 la citire 0,3 s). Starea vine doar din 0x88 / pre-flash dedus.
          photo = photo_event_active_;
        }
        photocell_sensor_->publish_state(photo);
      }

      // Check if we have enough data for the limit switch byte
      // Periodic polling must not override state mid-movement: only confirm when idle or asked.
      if (packet.size > IO_LIMIT_OFFSET &&
          (awaiting_confirmation_ || current_operation == cover::COVER_OPERATION_IDLE)) {
        uint8_t limit_state = packet.data[IO_LIMIT_OFFSET];

        switch (limit_state) {
          case 0x00:
            ESP_LOGD(TAG, "INF_IO: No limit switch active");
            // No limit switch info - INF_STATUS will handle confirmation
            break;
          case 0x01:
            ESP_LOGI(TAG, "Limit switch: CLOSED");
            this->position = cover::COVER_CLOSED;
            current_operation = cover::COVER_OPERATION_IDLE;
            if (awaiting_confirmation_) {
              ESP_LOGI(TAG, "Confirmed by limit switch: gate is fully closed");
            }
            awaiting_confirmation_ = false;
            publish_state_if_changed();
            break;
          case 0x02:
            ESP_LOGI(TAG, "Limit switch: OPEN");
            this->position = cover::COVER_OPEN;
            current_operation = cover::COVER_OPERATION_IDLE;
            if (awaiting_confirmation_) {
              ESP_LOGI(TAG, "Confirmed by limit switch: gate is fully open");
            }
            awaiting_confirmation_ = false;
            publish_state_if_changed();
            break;
          default:
            ESP_LOGD(TAG, "INF_IO: Unknown limit state 0x%02X", limit_state);
            break;
        }
      } else if (packet.size <= IO_LIMIT_OFFSET) {
        ESP_LOGW(TAG, "INF_IO packet too short for limit switch data");
      }
      break;
    }

    case INF_MAN: {
      // Manufacturer name response (null-terminated string)
      size_t str_len = packet.size - DATA_OFFSET - 1;  // -1 for checksum
      if (str_len > 0 && str_len < 64) {
        manufacturer_.assign(reinterpret_cast<const char*>(&packet.data[DATA_OFFSET]), str_len);
        // Remove null terminators and trailing garbage
        size_t null_pos = manufacturer_.find('\0');
        if (null_pos != std::string::npos) {
          manufacturer_.resize(null_pos);
        }
        ESP_LOGI(TAG, "Manufacturer: %s", manufacturer_.c_str());
      }
      break;
    }

    case INF_PRD: {
      // Product name response (null-terminated string)
      size_t str_len = packet.size - DATA_OFFSET - 1;  // -1 for checksum
      if (str_len > 0 && str_len < 64) {
        // Check if this is from OXI device
        if (has_oxi_ && packet.header.from == oxi_address_) {
          oxi_product_.assign(reinterpret_cast<const char*>(&packet.data[DATA_OFFSET]), str_len);
          size_t null_pos = oxi_product_.find('\0');
          if (null_pos != std::string::npos) {
            oxi_product_.resize(null_pos);
          }
          ESP_LOGI(TAG, "OXI Product: %s", oxi_product_.c_str());
        } else {
          // Product response from motor controller
          product_name_.assign(reinterpret_cast<const char*>(&packet.data[DATA_OFFSET]), str_len);
          // Remove null terminators and trailing garbage
          size_t null_pos = product_name_.find('\0');
          if (null_pos != std::string::npos) {
            product_name_.resize(null_pos);
          }
          ESP_LOGI(TAG, "Product: %s", product_name_.c_str());

          // Detect device-specific modes based on product name prefix
          if (product_name_.find(PRODUCT_WALKY) == 0) {
            is_walky_ = true;
            ESP_LOGI(TAG, "Detected Walky device - using 1-byte position mode");
          }
          if (product_name_.find(PRODUCT_ROBUS) == 0) {
            is_robus_ = true;
            ESP_LOGI(TAG, "Detected Robus device - position queries disabled during movement");
          }
        }
      }
      break;
    }

    case INF_FRM: {
      // Firmware version response (null-terminated string)
      size_t str_len = packet.size - DATA_OFFSET - 1;  // -1 for checksum
      if (str_len > 0 && str_len < 64) {
        // Check if this is from OXI device
        if (has_oxi_ && packet.header.from == oxi_address_) {
          oxi_firmware_.assign(reinterpret_cast<const char*>(&packet.data[DATA_OFFSET]), str_len);
          size_t null_pos = oxi_firmware_.find('\0');
          if (null_pos != std::string::npos) {
            oxi_firmware_.resize(null_pos);
          }
          ESP_LOGI(TAG, "OXI Firmware: %s", oxi_firmware_.c_str());
        } else {
          // Firmware response from motor controller
          firmware_version_.assign(reinterpret_cast<const char*>(&packet.data[DATA_OFFSET]), str_len);
          // Remove null terminators and trailing garbage
          size_t null_pos = firmware_version_.find('\0');
          if (null_pos != std::string::npos) {
            firmware_version_.resize(null_pos);
          }
          ESP_LOGI(TAG, "Firmware: %s", firmware_version_.c_str());
        }
      }
      break;
    }

    default: {
      // Parametri (orice registru GET neinterpretat mai sus): cache + log + senzori L1/L2 optionali
      if (packet.size > DATA_OFFSET) {
        uint8_t value = packet.data[DATA_OFFSET];
        int16_t prev = config_cache_[command];
        config_cache_[command] = value;
        if (prev != value) {
          ESP_LOGI(TAG, "Config 0x%02X = %u (0x%02X)", command, value, value);
        } else {
          ESP_LOGD(TAG, "Config 0x%02X = %u (unchanged)", command, value);
        }
        if (command == auto_close_register_ && auto_close_state_sensor_ != nullptr)
          auto_close_state_sensor_->publish_state(value != 0);
        if (command == photo_close_register_ && photo_close_state_sensor_ != nullptr)
          photo_close_state_sensor_->publish_state(value != 0);
      }
      break;
    }
  }
}

void BusT4Cover::parse_oxi_packet(const T4Packet &packet) {
  // OXI receiver packets contain remote control information
  // OXI packet format:
  //   data[9] = FOR_OXI (0x0A)
  //   data[10] = command (0x25 = remote list, 0x26 = button read)
  //   data[11] = subcommand
  //   data[12] = sequence/length
  //   data[13] = status
  //   data[14+] = payload

  if (packet.size < 15) return;

  uint8_t command = packet.data[10];
  uint8_t subcommand = packet.data[11];
  uint8_t sequence = packet.data[12];
  uint8_t status = packet.data[13];

  // Only process successful responses
  if (status != ERR_NONE) {
    return;
  }

  // Payload starts at data[14]
  const uint8_t* payload = &packet.data[14];

  // Remote control list packet (0x25)
  // Contains info about a remote that triggered an action
  if (command == OXI_REMOTE_LIST && subcommand == 0x01 && sequence == 0x0A) {
    // Remote serial number (4 bytes, little endian)
    uint32_t remote_serial = (payload[5] << 24) | (payload[4] << 16) | (payload[3] << 8) | payload[2];
    uint8_t remote_command = payload[8] >> 4;  // High nibble
    uint8_t remote_button = payload[5] >> 4;   // High nibble of byte 5
    uint8_t remote_mode = payload[7] + 1;
    uint8_t press_count = payload[6];

    ESP_LOGI(TAG, "Remote: serial=%08" PRIX32 ", cmd=%d, btn=%d, mode=%d, presses=%d",
             remote_serial, remote_command, remote_button, remote_mode, press_count);
  }

  // Button read packet (0x26, 0x41)
  // Direct button press detection
  if (command == OXI_BUTTON_READ && subcommand == 0x41 && sequence == 0x08) {
    uint8_t button = payload[0] >> 4;  // High nibble
    uint32_t remote_serial = (payload[0] & 0x0F) | (payload[1] << 4) | (payload[2] << 12) | (payload[3] << 20);

    ESP_LOGI(TAG, "Button press: btn=%d, remote=%05" PRIX32, button, remote_serial);
  }
}

void BusT4Cover::init_device() {
  // State machine for gradual initialization
  // Each call advances one step to avoid flooding the bus

  switch (init_step_) {
    case 0: {
      // Step 0: Discover devices on the bus
      discovery_attempts_++;
      ESP_LOGI(TAG, "Initializing device - discovering... (attempt %d)", discovery_attempts_);
      T4Source broadcast{0xFF, 0xFF};
      uint8_t who_msg[5] = { FOR_ALL, INF_WHO, REQ_GET, 0x00, 0x00 };
      T4Packet who_packet(broadcast, parent_->get_address(), DMP, who_msg, sizeof(who_msg));
      write(&who_packet, 0);
      break;
    }

    case 1:
      // Step 1: Request motor type
      ESP_LOGD(TAG, "Init step 1: requesting motor type");
      send_info_request(FOR_CU, INF_TYPE);
      init_step_ = 2;
      break;

    case 2:
      // Step 2: Request product name (for device-specific behavior detection)
      ESP_LOGD(TAG, "Init step 2: requesting product name");
      send_info_request(FOR_ALL, INF_PRD);
      init_step_ = 3;
      break;

    case 3:
      // Step 3: Request manufacturer
      ESP_LOGD(TAG, "Init step 3: requesting manufacturer");
      send_info_request(FOR_ALL, INF_MAN);
      init_step_ = 4;
      break;

    case 4:
      // Step 4: Request firmware version
      ESP_LOGD(TAG, "Init step 4: requesting firmware version");
      send_info_request(FOR_ALL, INF_FRM);
      init_step_ = 5;
      break;

    case 5:
      // Step 5: Request open/close positions
      ESP_LOGD(TAG, "Init step 5: requesting position limits");
      send_info_request(FOR_CU, INF_POS_MAX);
      send_info_request(FOR_CU, INF_POS_MIN);
      init_step_ = 6;
      break;

    case 6:
      // Step 6: Request max encoder position
      ESP_LOGD(TAG, "Init step 6: requesting max encoder position");
      send_info_request(FOR_CU, INF_MAX_OPN);
      init_step_ = 7;
      break;

    case 7:
      // Step 7: Request status
      ESP_LOGD(TAG, "Init step 7: requesting status");
      send_info_request(FOR_CU, INF_STATUS);
      init_step_ = 8;
      break;

    case 8:
      // Step 8: Initialization complete
      ESP_LOGI(TAG, "Device initialization complete");
      init_ok_ = true;
      init_step_ = 9;
      publish_state_if_changed();
      break;

    default:
      // Already initialized
      break;
  }
}

void BusT4Cover::init_oxi_device() {
  if (!has_oxi_) return;

  ESP_LOGI(TAG, "Querying OXI device at 0x%02X.%02X",
           oxi_address_.address, oxi_address_.endpoint);

  // Query OXI device info
  // Build packets targeting the OXI address
  uint8_t prd_msg[5] = { FOR_ALL, INF_PRD, REQ_GET, 0x00, 0x00 };
  T4Packet prd_packet(oxi_address_, parent_->get_address(), DMP, prd_msg, sizeof(prd_msg));
  write(&prd_packet, 0);

  uint8_t hwr_msg[5] = { FOR_ALL, INF_HWR, REQ_GET, 0x00, 0x00 };
  T4Packet hwr_packet(oxi_address_, parent_->get_address(), DMP, hwr_msg, sizeof(hwr_msg));
  write(&hwr_packet, 0);

  uint8_t frm_msg[5] = { FOR_ALL, INF_FRM, REQ_GET, 0x00, 0x00 };
  T4Packet frm_packet(oxi_address_, parent_->get_address(), DMP, frm_msg, sizeof(frm_msg));
  write(&frm_packet, 0);
}

void BusT4Cover::request_position() {
  if (parent_ == nullptr) return;
  send_info_request(FOR_CU, INF_CUR_POS);
}

void BusT4Cover::request_status() {
  if (parent_ == nullptr) return;
  send_info_request(FOR_CU, INF_STATUS);
}

void BusT4Cover::request_status_confirmation() {
  if (parent_ == nullptr) return;
  ESP_LOGD(TAG, "Requesting I/O state and status for confirmation");
  awaiting_confirmation_ = true;
  // Request both - I/O for limit switches (if supported), status as fallback
  send_info_request(FOR_CU, INF_IO);
  send_info_request(FOR_CU, INF_STATUS);
}

void BusT4Cover::request_io_state() {
  if (parent_ == nullptr || !init_ok_) return;
  send_info_request(FOR_CU, INF_IO);
}

void BusT4Cover::request_config(uint8_t reg) {
  if (parent_ == nullptr || !init_ok_) return;
  send_info_request(FOR_CU, static_cast<T4InfoCommand>(reg));
}

void BusT4Cover::update_position(uint16_t encoder_pos) {
  // Viteza reala (fractie de cursa pe secunda) din doua pachete consecutive ale aceleiasi miscari
  uint32_t t_enc = millis();
  if (has_encoder_ && last_encoder_update_ != 0 && t_enc - last_encoder_update_ < 2000 &&
      movement_start_time_ != 0 && (int32_t) (last_encoder_update_ - movement_start_time_) >= 0 &&
      pos_max_ > pos_min_) {
    float d = std::fabs((float) encoder_pos - (float) pos_current_) / (float) (pos_max_ - pos_min_);
    encoder_speed_ = d / ((t_enc - last_encoder_update_) / 1000.0f);
  } else {
    encoder_speed_ = 0.0f;
  }
  pos_current_ = encoder_pos;

  // Mark that we have encoder support and update timestamp
  has_encoder_ = true;
  last_encoder_update_ = t_enc;
  position_known_ = true;
  position_restored_ = false;

  // Convert encoder position to percentage
  if (pos_max_ > pos_min_) {
    float pos = static_cast<float>(encoder_pos - pos_min_) / static_cast<float>(pos_max_ - pos_min_);
    pos = std::max(0.0f, std::min(1.0f, pos));  // Clamp to 0-1

    // Consider very small values as fully closed
    if (pos < CLOSED_POSITION_THRESHOLD) {
      pos = cover::COVER_CLOSED;
    }

    this->position = pos;
    encoder_position_ = pos;
    ESP_LOGD(TAG, "Encoder position: %d -> %.1f%%", encoder_pos, pos * 100);
  }

  publish_state_if_changed();
}

void BusT4Cover::publish_state_if_changed() {
  // Tinta partiala NU se sterge aici: intre comanda si pornire (pre-flash ~3 s) poarta e inca IDLE.
  // Se sterge la oprire / capat de cursa / timeout (loop).

  // Only publish if something changed
  if (last_published_op_ != current_operation || last_published_pos_ != this->position) {
    this->publish_state();
    last_published_op_ = current_operation;
    last_published_pos_ = this->position;
  }
}

void BusT4Cover::start_learning_open() {
  if (!auto_learn_timing_) return;

  ESP_LOGI(TAG, "Starting to learn open duration (gate opening from closed)");
  learning_open_ = true;
  learning_close_ = false;
  learning_start_time_ = millis();
}

void BusT4Cover::start_learning_close() {
  if (!auto_learn_timing_) return;

  ESP_LOGI(TAG, "Starting to learn close duration (gate closing from open)");
  learning_close_ = true;
  learning_open_ = false;
  learning_start_time_ = millis();
}

void BusT4Cover::finish_learning_open() {
  if (!learning_open_ || learning_start_time_ == 0) return;

  uint32_t learned_duration = millis() - learning_start_time_;

  // Validate the learned duration
  if (learned_duration < MIN_LEARNED_DURATION) {
    ESP_LOGW(TAG, "Learned open duration too short (%.1fs), ignoring", learned_duration / 1000.0f);
    return;
  }
  if (learned_duration > MAX_LEARNED_DURATION) {
    ESP_LOGW(TAG, "Learned open duration too long (%.1fs), ignoring", learned_duration / 1000.0f);
    return;
  }
  if (close_duration_ != 20000 && learned_duration < close_duration_ * 6 / 10) {
    ESP_LOGW(TAG, "Learned open duration %.1fs is far below close duration %.1fs, ignoring",
             learned_duration / 1000.0f, close_duration_ / 1000.0f);
    cancel_learning();
    return;
  }

  // Check if this differs significantly from current value
  float deviation = std::abs((float)learned_duration - (float)open_duration_) / (float)open_duration_;

  if (deviation > LEARNING_DEVIATION_THRESHOLD || open_duration_ == 20000) {
    ESP_LOGI(TAG, "Learned new open duration: %.1fs (was %.1fs, deviation %.0f%%)",
             learned_duration / 1000.0f, open_duration_ / 1000.0f, deviation * 100);
    open_duration_ = learned_duration;
    save_learned_durations();
  } else {
    ESP_LOGD(TAG, "Open duration unchanged (learned %.1fs, current %.1fs, deviation %.0f%%)",
             learned_duration / 1000.0f, open_duration_ / 1000.0f, deviation * 100);
  }

  learning_open_ = false;
  learning_start_time_ = 0;
}

void BusT4Cover::finish_learning_close() {
  if (!learning_close_ || learning_start_time_ == 0) return;

  uint32_t learned_duration = millis() - learning_start_time_;

  // Validate the learned duration
  if (learned_duration < MIN_LEARNED_DURATION) {
    ESP_LOGW(TAG, "Learned close duration too short (%.1fs), ignoring", learned_duration / 1000.0f);
    return;
  }
  if (learned_duration > MAX_LEARNED_DURATION) {
    ESP_LOGW(TAG, "Learned close duration too long (%.1fs), ignoring", learned_duration / 1000.0f);
    return;
  }
  // O cursa completa de inchidere nu poate fi mult mai scurta decat deschiderea (aceeasi poarta)
  if (open_duration_ != 20000 && learned_duration < open_duration_ * 6 / 10) {
    ESP_LOGW(TAG, "Learned close duration %.1fs is far below open duration %.1fs, ignoring",
             learned_duration / 1000.0f, open_duration_ / 1000.0f);
    cancel_learning();
    return;
  }

  // Check if this differs significantly from current value
  float deviation = std::abs((float)learned_duration - (float)close_duration_) / (float)close_duration_;

  if (deviation > LEARNING_DEVIATION_THRESHOLD || close_duration_ == 20000) {
    ESP_LOGI(TAG, "Learned new close duration: %.1fs (was %.1fs, deviation %.0f%%)",
             learned_duration / 1000.0f, close_duration_ / 1000.0f, deviation * 100);
    close_duration_ = learned_duration;
    save_learned_durations();
  } else {
    ESP_LOGD(TAG, "Close duration unchanged (learned %.1fs, current %.1fs, deviation %.0f%%)",
             learned_duration / 1000.0f, close_duration_ / 1000.0f, deviation * 100);
  }

  learning_close_ = false;
  learning_start_time_ = 0;
}

void BusT4Cover::cancel_learning() {
  if (learning_open_ || learning_close_) {
    ESP_LOGD(TAG, "Learning cancelled (movement interrupted)");
  }
  learning_open_ = false;
  learning_close_ = false;
  learning_start_time_ = 0;
}

void BusT4Cover::save_learned_durations() {
  LearnedDurations data;
  data.open_duration = open_duration_;
  data.close_duration = close_duration_;
  data.valid = true;

  if (pref_.save(&data)) {
    ESP_LOGI(TAG, "Saved learned durations to flash (open: %.1fs, close: %.1fs)",
             open_duration_ / 1000.0f, close_duration_ / 1000.0f);
  } else {
    ESP_LOGW(TAG, "Failed to save learned durations to flash");
  }
}

void BusT4Cover::load_saved_position() {
  pos_pref_ = global_preferences->make_preference<SavedPosition>(fnv1_hash("bus_t4_cover_position"));
  SavedPosition data;
  if (pos_pref_.load(&data) && data.magic == POSITION_MAGIC && data.position >= 0.0f && data.position <= 1.0f) {
    this->position = data.position;
    pos_current_ = data.encoder;
    saved_position_ = data.position;
    position_restored_ = true;
    ESP_LOGI(TAG, "Restored last position from flash: %.0f%% (encoder %d), waiting for control unit status",
             data.position * 100, data.encoder);
  } else {
    ESP_LOGD(TAG, "No saved position in flash");
  }
}

// Salveaza pozitia in flash cand poarta sta (dupa 2 s de repaus) si s-a schimbat fata de ultima salvare.
// Doar daca pozitia e confirmata, ca valoarea implicita de la pornire sa nu suprascrie una buna.
// Scrieri: ~2 pe ciclu de poarta, deci uzura flash-ului e neglijabila.
void BusT4Cover::save_position_if_needed(uint32_t now) {
  if (current_operation != cover::COVER_OPERATION_IDLE) {
    idle_since_ = 0;
    return;
  }
  if (idle_since_ == 0) {
    idle_since_ = now;
    return;
  }
  if (!position_known_ || now - idle_since_ < 2000) return;
  if (saved_position_ >= 0.0f && std::fabs(this->position - saved_position_) < 0.005f) return;

  SavedPosition data;
  data.position = this->position;
  data.encoder = pos_current_;
  data.magic = POSITION_MAGIC;
  saved_position_ = this->position;  // nu reincercam in bucla chiar daca scrierea esueaza
  if (pos_pref_.save(&data)) {
    global_preferences->sync();  // scrie imediat (altfel ESPHome amana pana la 1 min)
    ESP_LOGI(TAG, "Saved position to flash: %.0f%% (encoder %d)", data.position * 100, data.encoder);
  } else {
    ESP_LOGW(TAG, "Failed to save position to flash");
  }
}

void BusT4Cover::load_learned_durations() {
  // Initialize preferences with a unique hash based on component
  pref_ = global_preferences->make_preference<LearnedDurations>(fnv1_hash("bus_t4_cover_timing"));

  LearnedDurations data;
  if (pref_.load(&data) && data.valid) {
    // Validate loaded values
    if (data.open_duration >= MIN_LEARNED_DURATION && data.open_duration <= MAX_LEARNED_DURATION) {
      open_duration_ = data.open_duration;
      ESP_LOGI(TAG, "Loaded open duration from flash: %.1fs", open_duration_ / 1000.0f);
    }
    if (data.close_duration >= MIN_LEARNED_DURATION && data.close_duration <= MAX_LEARNED_DURATION) {
      close_duration_ = data.close_duration;
      ESP_LOGI(TAG, "Loaded close duration from flash: %.1fs", close_duration_ / 1000.0f);
    }
    // Reparatie: o durata invatata gresit (cursa scurtata de o inversare) e mult sub cealalta
    if (open_duration_ != 20000 && close_duration_ < open_duration_ * 6 / 10) {
      ESP_LOGW(TAG, "Close duration %.1fs implausible vs open %.1fs, reset to open duration",
               close_duration_ / 1000.0f, open_duration_ / 1000.0f);
      close_duration_ = open_duration_;
      save_learned_durations();
    } else if (close_duration_ != 20000 && open_duration_ < close_duration_ * 6 / 10) {
      ESP_LOGW(TAG, "Open duration %.1fs implausible vs close %.1fs, reset to close duration",
               open_duration_ / 1000.0f, close_duration_ / 1000.0f);
      open_duration_ = close_duration_;
      save_learned_durations();
    }
  } else {
    ESP_LOGD(TAG, "No saved timing data found, using defaults");
  }
}

// Motor controller configuration commands (SET)
// These change the motor controller's settings via the Nice Bus T4 protocol

void BusT4Cover::set_auto_close(bool enable) {
  ESP_LOGI(TAG, "Setting auto-close (L1) to %s", enable ? "ON" : "OFF");
  send_config_set(CFG_AUTOCLS, enable ? 0x01 : 0x00);
}

void BusT4Cover::set_photo_close(bool enable) {
  ESP_LOGI(TAG, "Setting photo-close (L2) to %s", enable ? "ON" : "OFF");
  send_config_set(CFG_PH_CLS, enable ? 0x01 : 0x00);
}

void BusT4Cover::set_always_close(bool enable) {
  ESP_LOGI(TAG, "Setting always-close (L3) to %s", enable ? "ON" : "OFF");
  send_config_set(CFG_ALW_CLS, enable ? 0x01 : 0x00);
}

void BusT4Cover::set_standby(bool enable) {
  ESP_LOGI(TAG, "Setting standby mode to %s", enable ? "ON" : "OFF");
  send_config_set(CFG_STANDBY, enable ? 0x01 : 0x00);
}

void BusT4Cover::set_peak_mode(bool enable) {
  ESP_LOGI(TAG, "Setting peak mode to %s", enable ? "ON" : "OFF");
  send_config_set(CFG_PEAK, enable ? 0x01 : 0x00);
}

void BusT4Cover::set_pre_flash(bool enable) {
  ESP_LOGI(TAG, "Setting pre-flash warning to %s", enable ? "ON" : "OFF");
  send_config_set(CFG_PRE_FLASH, enable ? 0x01 : 0x00);
}

void BusT4Cover::send_raw_cmd(const std::string &data) {
  // Parse hex string - remove all non-hex characters and convert pairs to bytes
  // Accepts formats like "55.0C.00.FF..." or "550C00FF..."
  std::string hex_data = data;
  hex_data.erase(std::remove_if(hex_data.begin(), hex_data.end(),
      [](unsigned char c) { return !std::isxdigit(c); }), hex_data.end());

  if (hex_data.empty() || hex_data.size() % 2 != 0) {
    ESP_LOGW(TAG, "Invalid raw command: %s", data.c_str());
    return;
  }

  std::vector<uint8_t> bytes;
  for (size_t i = 0; i + 1 < hex_data.size(); i += 2) {
    bytes.push_back(static_cast<uint8_t>(std::strtol(hex_data.substr(i, 2).c_str(), nullptr, 16)));
  }

  if (bytes.empty()) return;

  ESP_LOGI(TAG, "Sending raw command: %s", format_hex_pretty(bytes).c_str());
  parent_->write_raw(bytes.data(), bytes.size());
}

uint32_t BusT4Cover::get_discovery_interval() const {
  // Exponential backoff: 1s, 2s, 4s, 8s, then cap at 10s
  // This avoids flooding the bus while still retrying periodically
  static const uint32_t intervals[] = {1000, 2000, 4000, 8000, 10000};
  uint8_t idx = std::min(discovery_attempts_, (uint8_t)4);
  return intervals[idx];
}

} // namespace esphome::bus_t4
