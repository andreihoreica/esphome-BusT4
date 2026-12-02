#pragma once

#include "esphome/components/cover/cover.h"
#include "esphome/core/preferences.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "../bus_t4.h"
#include <string>

namespace esphome::bus_t4 {

// Position update interval during movement (ms)
static constexpr uint32_t POSITION_UPDATE_INTERVAL = 500;

// Position threshold below which cover is considered fully closed
static constexpr float CLOSED_POSITION_THRESHOLD = 0.007f;

// Minimum valid learned duration (ms) - ignore if shorter
static constexpr uint32_t MIN_LEARNED_DURATION = 3000;  // 3 seconds

// Maximum valid learned duration (ms) - ignore if longer
static constexpr uint32_t MAX_LEARNED_DURATION = 300000;  // 5 minutes

// Deviation threshold for updating learned values (10%)
static constexpr float LEARNING_DEVIATION_THRESHOLD = 0.10f;

// Structure for persisting learned durations
struct LearnedDurations {
  uint32_t open_duration;
  uint32_t close_duration;
  bool valid;  // Set to true after first successful learning
};

// Ultima pozitie cunoscuta, salvata in flash la fiecare oprire (restaurata dupa repornirea ESP-ului)
struct SavedPosition {
  float position;     // 0..1
  uint16_t encoder;   // valoarea bruta din encoder (0 daca nu era cunoscuta)
  uint32_t magic;     // POSITION_MAGIC = date valide
};
static constexpr uint32_t TARGET_STOP_LEAD_MS = 600;  // comanda -> oprire ~0,6 s (masurat 02.12: 0x88 la +0,6 s)
static constexpr uint32_t POSITION_MAGIC = 0x504F5331;  // "POS1"

// Known product identifiers for device-specific handling
// Products starting with WLA = Walky (uses 1-byte position)
static const std::string PRODUCT_WALKY = "WLA";
// Products starting with ROB = Robus family (no position query during movement)
static const std::string PRODUCT_ROBUS = "ROB";

class BusT4Cover : public cover::Cover, public BusT4Device, public Component {
 public:
  BusT4Cover() = default;

  cover::CoverTraits get_traits() override;

  void setup() override;
  void loop() override;
  void dump_config() override;

  // Called when a packet is received from the bus
  void on_packet(const T4Packet &packet) override;

  // Configuration setters (from YAML)
  void set_open_duration(uint32_t duration) { open_duration_ = duration; }
  void set_close_duration(uint32_t duration) { close_duration_ = duration; }
  void set_auto_learn_timing(bool enable) { auto_learn_timing_ = enable; }
  void set_position_report_interval(uint32_t interval) { position_report_interval_ = interval; }

  // --- I/O diagnostic (INF_IO 0xD1): photocell / limit switches ---
  void set_photocell_sensor(binary_sensor::BinarySensor *s) { photocell_sensor_ = s; }
  // Raspunsul complet INF_IO (0xD1) ca text hex, publicat la fiecare schimbare (diagnoza)
  void set_io_raw_sensor(text_sensor::TextSensor *s) { io_raw_sensor_ = s; }
  void set_remote_pressed_sensor(binary_sensor::BinarySensor *s) { remote_pressed_sensor_ = s; }
  void set_remote_button_sensor(text_sensor::TextSensor *s) { remote_button_sensor_ = s; }
  void set_photocell_byte(uint8_t b) { photocell_byte_ = b; }
  void set_photocell_mask(uint8_t m) { photocell_mask_ = m; }
  // Robus + BlueBUS (ex. PHW prin IBW): bitul e 1 = fascicul liber, si e valid doar cu poarta
  // oprita deschisa sau in inchidere (cu poarta inchisa, standby opreste BlueBUS -> bit 0).
  void set_photocell_active_low(bool v) { photocell_active_low_ = v; }
  void set_io_poll_interval(uint32_t ms) { io_poll_interval_ = ms; }
  void set_io_poll_interval_closed(uint32_t ms) { io_poll_interval_closed_ = ms; }
  void set_io_poll_interval_open(uint32_t ms) { io_poll_interval_open_ = ms; }
  void set_io_poll_while_moving(bool v) { io_poll_while_moving_ = v; }
  // Cerere manuala I/O (apelabila din lambda)
  void request_io_state();

  // --- Citire parametri reali din centrala (GET pe registre 0x80-0x9F) ---
  void set_auto_close_state_sensor(binary_sensor::BinarySensor *s) { auto_close_state_sensor_ = s; }
  void set_photo_close_state_sensor(binary_sensor::BinarySensor *s) { photo_close_state_sensor_ = s; }
  void set_auto_close_register(uint8_t r) { auto_close_register_ = r; }
  void set_photo_close_register(uint8_t r) { photo_close_register_ = r; }
  void set_config_readback_interval(uint32_t ms) { config_readback_interval_ = ms; }
  // Cere valoarea unui registru de configurare; raspunsul apare in log ("Config 0x.. = ..")
  void request_config(uint8_t reg);
  // Ultima valoare citita pentru registru (orice registru 0x00-0xFF), -1 daca nu e cunoscuta
  int16_t get_config_value(uint8_t reg) const { return config_cache_[reg]; }

  // Motor controller configuration (runtime)
  // These send commands to the motor controller to change its settings
  void set_auto_close(bool enable);      // L1 - Auto-close after opening
  void set_photo_close(bool enable);     // L2 - Close after photo sensor clears
  void set_always_close(bool enable);    // L3 - Always close (ignore hold-open)
  void set_standby(bool enable);         // Standby mode (power saving)
  void set_peak_mode(bool enable);       // Peak mode (faster operation)
  void set_pre_flash(bool enable);       // Pre-flash warning light

  // Raw command for debugging/testing
  // Accepts hex string like "55.0C.00.FF..." or "550C00FF..."
  void send_raw_cmd(const std::string &data);

 protected:
  void control(const cover::CoverCall &call) override;

 private:
  // Parse different packet types
  void parse_dep_packet(const T4Packet &packet);
  void parse_dmp_packet(const T4Packet &packet);
  void parse_oxi_packet(const T4Packet &packet);  // OXI receiver (remote control)

  // Request current position from controller
  void request_position();

  // Request status from controller
  void request_status();

  // Update position from encoder value
  void update_position(uint16_t encoder_pos);

  // Publish state only if changed
  void publish_state_if_changed();

  // Device initialization
  void init_device();
  void init_oxi_device();  // Initialize OXI receiver (if present)
  bool init_ok_{false};
  uint8_t init_step_{0};  // Initialization state machine step
  uint8_t discovery_attempts_{0};  // Discovery retry counter for exponential backoff
  uint32_t get_discovery_interval() const;  // Get current discovery retry interval

  // Device identification - for device-specific handling
  std::string product_name_;           // Product name (e.g., "WLA1", "ROBUSHSR10")
  std::string manufacturer_;           // Manufacturer name
  std::string firmware_version_;       // Firmware version string
  bool is_walky_{false};               // Walky gates: 1-byte position values
  bool is_robus_{false};               // Robus gates: no position query during movement

  // OXI receiver tracking
  T4Source oxi_address_{0x00, 0x00};   // OXI receiver address (if present)
  bool has_oxi_{false};                // Whether OXI receiver was found
  std::string oxi_product_;            // OXI product name
  std::string oxi_firmware_;           // OXI firmware version

  // Position tracking
  uint16_t pos_max_{2048};    // Encoder position for fully open
  uint16_t pos_min_{0};       // Encoder position for fully closed
  uint16_t pos_current_{0};   // Current encoder position
  float encoder_position_{0.0f};  // Last encoder position as 0..1

  // Motor type
  T4MotorType motor_type_{MOTOR_SLIDING};

  // Target position for time-based positioning
  float target_position_{-1.0f};

  // Time-based position tracking (for gates without encoder feedback)
  // Configure open_duration and close_duration in seconds
  uint32_t open_duration_{20000};   // Time to fully open (ms) - default 20s
  uint32_t close_duration_{20000};  // Time to fully close (ms) - default 20s
  uint32_t movement_start_time_{0}; // When current movement started
  float position_at_start_{0.0f};   // Position when movement started

  // Auto-learning for open/close durations
  bool auto_learn_timing_{true};         // Whether to auto-learn timing
  bool learning_open_{false};            // Currently learning open duration
  bool learning_close_{false};           // Currently learning close duration
  uint32_t learning_start_time_{0};      // When learning movement started
  ESPPreferenceObject pref_;             // Preference storage for learned values
  ESPPreferenceObject pos_pref_;         // Preference storage for the last position
  bool position_known_{false};           // pozitia a fost confirmata (capat de cursa / encoder / restaurare)
  bool position_restored_{false};        // pozitia vine din flash, inca neconfirmata de centrala
  float saved_position_{-1.0f};          // ultima valoare scrisa in flash
  uint32_t idle_since_{0};
  float encoder_speed_{0.0f};            // viteza masurata din encoder (fractie de cursa / s)
  uint32_t target_set_time_{0};
  uint32_t partial_close_at_{0};         // cand inchide ESP-ul dupa o pozitie partiala (0 = nu)          // cand s-a cerut pozitia partiala
  float target_reported_{-1.0f};         // ultima tinta la care s-a oprit (pentru log)
  ESPPreferenceObject remote_pref_;      // ultimul buton de telecomanda
  uint8_t last_remote_button_[2]{0, 0};
  uint8_t photo_pending_ctx_{0};         // context 0x88 in asteptare (fotocelula vs oprire)
  uint32_t photo_pending_time_{0};       // momentul 0x88 (0 = nimic in asteptare)               // momentul in care poarta a devenit IDLE

  // Timing
  uint32_t last_position_update_{0};
  uint32_t last_position_publish_{0};  // Rate-limit position publishing
  uint32_t position_report_interval_{1000};  // Position report rate (ms)
  uint32_t last_init_attempt_{0};
  uint32_t last_status_refresh_{0};  // Periodic status refresh

  // Position source tracking
  bool has_encoder_{false};          // True if device reports encoder positions
  uint32_t last_encoder_update_{0};  // Last time we got encoder data

  // State tracking for change detection
  cover::CoverOperation last_published_op_{cover::COVER_OPERATION_IDLE};
  float last_published_pos_{-1.0f};

  // Helper methods for learning
  void start_learning_open();
  void start_learning_close();
  void finish_learning_open();
  void finish_learning_close();
  void cancel_learning();
  void save_learned_durations();
  void load_learned_durations();
  void load_saved_position();
  void save_position_if_needed(uint32_t now);
  void stop_at_target_(bool opening, float estimated);

  // Request status confirmation after unexpected stop
  void request_status_confirmation();
  bool awaiting_confirmation_{false};
  cover::CoverOperation last_operation_{cover::COVER_OPERATION_IDLE};

  // I/O diagnostic
  binary_sensor::BinarySensor *photocell_sensor_{nullptr};
  uint8_t photocell_byte_{2};      // offset fata de inceputul payload-ului (DATA_OFFSET)
  uint8_t photocell_mask_{0x04};
  bool photocell_active_low_{false};
  uint32_t last_overrun_check_{0};
  bool photo_powered_{false};
  binary_sensor::BinarySensor *remote_pressed_sensor_{nullptr};
  text_sensor::TextSensor *remote_button_sensor_{nullptr};
  uint32_t remote_press_time_{0};
  bool photo_idle_obstructed_{false};
  bool photo_event_active_{false};
  uint32_t photo_event_time_{0};
  uint32_t photo_pulse_until_{0};
  uint32_t open_since_{0};
  bool photo_seen_this_cycle_{false};
  uint32_t io_poll_interval_{1000};          // cat poarta nu e inchisa
  uint32_t io_poll_interval_closed_{10000};  // cat poarta e inchisa
  uint32_t io_poll_interval_open_{1000};     // cat poarta e oprita deschisa
  bool io_poll_while_moving_{false};         // Robus: implicit fara interogari in miscare
  uint32_t last_io_poll_{0};
  text_sensor::TextSensor *io_raw_sensor_{nullptr};
  uint8_t last_io_payload_[32]{};
  uint8_t last_io_len_{0};
  bool io_payload_seen_{false};

  // Config readback
  binary_sensor::BinarySensor *auto_close_state_sensor_{nullptr};
  binary_sensor::BinarySensor *photo_close_state_sensor_{nullptr};
  uint8_t auto_close_register_{0x80};
  uint8_t photo_close_register_{0x84};
  uint32_t config_readback_interval_{60000};
  uint32_t last_config_readback_{0};
  int16_t config_cache_[256];  // initializat cu -1 in setup()
};

} // namespace esphome::bus_t4
