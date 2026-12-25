#include "mcp7940n.h"

#include <ctime>
#include <memory>
#include <utility>

#include "absl/log/log.h"
#include "absl/strings/str_format.h"

namespace eight_bit {

namespace {
uint8_t to_bcd(int value) {
  return static_cast<uint8_t>(((value / 10) << 4) | (value % 10));
}

int from_bcd(uint8_t value) { return (value >> 4) * 10 + (value & 0x0F); }

constexpr uint8_t kRegSeconds = 0x00;
constexpr uint8_t kRegMinutes = 0x01;
constexpr uint8_t kRegHours = 0x02;
constexpr uint8_t kRegWeekday = 0x03;
constexpr uint8_t kRegDate = 0x04;
constexpr uint8_t kRegMonth = 0x05;
constexpr uint8_t kRegYear = 0x06;

constexpr uint8_t kStartOscillator = 0x80;    // ST, in RTCSEC
constexpr uint8_t k12HourMode = 0x40;         // 12/24, in RTCHOUR
constexpr uint8_t kPm = 0x20;                 // AM/PM, in RTCHOUR
constexpr uint8_t kOscillatorRunning = 0x20;  // OSCRUN, in RTCWKDAY
constexpr uint8_t kBatteryEnabled = 0x08;     // VBATEN, in RTCWKDAY
constexpr uint8_t kLeapYear = 0x20;           // LPYR, in RTCMTH

bool is_leap_year(int two_digit_year) { return two_digit_year % 4 == 0; }
}  // namespace

std::unique_ptr<MCP7940N> MCP7940N::create(IOPort* port_a, Clock clock) {
  return std::unique_ptr<MCP7940N>(new MCP7940N(port_a, std::move(clock)));
}

MCP7940N::MCP7940N(IOPort* port_a, Clock clock)
    : port_a_(port_a), clock_(std::move(clock)) {
  // Neither line is driven yet, they are pulled up.
  port_a_->provide_inputs(kSCLMask | kSDAMask, kSCLMask | kSDAMask);
  port_a_->register_ddr_change_callback([this](uint8_t) { update_lines(); });
  port_a_->register_output_change_callback([this](uint8_t) { update_lines(); });

  last_update_ = clock_();
  std::tm local_time = {};
  localtime_r(&last_update_, &local_time);
  registers_[kRegSeconds] = kStartOscillator;
  registers_[kRegWeekday] = kBatteryEnabled;
  set_time_registers(local_time);
}

void MCP7940N::update_lines() {
  const uint8_t levels = port_a_->read_output_register() |
                         ~port_a_->read_data_direction_register();
  const bool new_scl = (levels & kSCLMask) != 0;
  const bool new_sda = (levels & kSDAMask) != 0;

  if (new_scl != scl_) {
    scl_ = new_scl;
    sda_ = new_sda;
    if (new_scl) {
      on_scl_rising();
    } else {
      on_scl_falling();
    }
  } else if (new_sda != sda_) {
    sda_ = new_sda;
    if (scl_) {
      if (!new_sda) {
        on_start();
      } else {
        on_stop();
      }
    }
    // SDA change while SCL is low: data setup, ignored.
  }
}

void MCP7940N::on_start() {
  VLOG(2) << "MCP7940N: START";
  // The chip buffers the time at this point too, so that a sequential read
  // can't see a partial rollover.
  advance_time();
  release_sda();
  state_ = State::kReceivingAddr;
  bit_count_ = 0;
  current_byte_ = 0;
}

void MCP7940N::on_stop() {
  VLOG(2) << "MCP7940N: STOP";
  release_sda();
  state_ = State::kIdle;
}

void MCP7940N::on_scl_falling() {
  switch (state_) {
    case State::kReceivingAddr:
    case State::kReceivingReg:
    case State::kReceivingData:
      if (bit_count_ == 8) {
        if (state_ == State::kReceivingAddr &&
            (current_byte_ >> 1) != kDeviceAddress) {
          // Not for us. Stay quiet until the next START.
          state_ = State::kIdle;
          break;
        }
        // Byte complete — ACK it by driving SDA low.
        port_a_->provide_inputs(0, kSDAMask);
        acking_prev_state_ = state_;
        state_ = State::kAcking;
      }
      break;

    case State::kAcking: {
      // ACK was clocked; release SDA and transition to the next state.
      release_sda();
      if (acking_prev_state_ == State::kReceivingAddr) {
        if (is_read_) {
          state_ = State::kSendingData;
          send_byte_ = read_register(reg_pointer_);
          bit_count_ = 0;
          drive_sda_bit();  // prepare bit 7 before the first SCL rising
        } else {
          state_ = State::kReceivingReg;
          bit_count_ = 0;
          current_byte_ = 0;
        }
      } else if (acking_prev_state_ == State::kReceivingReg) {
        state_ = State::kReceivingData;
        bit_count_ = 0;
        current_byte_ = 0;
      } else if (acking_prev_state_ == State::kReceivingData) {
        // Continue accepting data bytes (multi-byte write).
        state_ = State::kReceivingData;
        bit_count_ = 0;
        current_byte_ = 0;
      }
      break;
    }

    case State::kSendingData:
      drive_sda_bit();
      break;

    case State::kMasterAcking:
      // Release SDA so the master can drive ACK or NACK.
      release_sda();
      break;

    case State::kIdle:
      break;
  }
}

void MCP7940N::on_scl_rising() {
  switch (state_) {
    case State::kReceivingAddr:
    case State::kReceivingReg:
    case State::kReceivingData:
      current_byte_ = static_cast<uint8_t>((current_byte_ << 1) | (sda_ ? 1 : 0));
      ++bit_count_;
      break;

    case State::kAcking:
      // Process the completed byte now that the ACK clock edge has arrived.
      if (acking_prev_state_ == State::kReceivingAddr) {
        is_read_ = (current_byte_ & 1) != 0;
        VLOG(2) << absl::StreamFormat("MCP7940N: addr byte 0x%02X (%s)",
                                      current_byte_,
                                      is_read_ ? "READ" : "WRITE");
      } else if (acking_prev_state_ == State::kReceivingReg) {
        reg_pointer_ = current_byte_;
        VLOG(2) << absl::StreamFormat("MCP7940N: reg pointer = 0x%02X",
                                      reg_pointer_);
      } else if (acking_prev_state_ == State::kReceivingData) {
        write_register(reg_pointer_, current_byte_);
        ++reg_pointer_;
      }
      break;

    case State::kSendingData:
      ++bit_count_;
      if (bit_count_ == 8) {
        // All 8 bits sent.  Keep driving SDA until the next falling edge
        // (the master's ACK/NACK clock) so the master can still sample the
        // LSB; we release SDA there in on_scl_falling / kMasterAcking.
        state_ = State::kMasterAcking;
      }
      break;

    case State::kMasterAcking:
      if (sda_) {
        // NACK: master is done reading.
        VLOG(2) << "MCP7940N: NACK from master";
        state_ = State::kIdle;
      } else {
        // ACK: advance to the next register and keep sending.
        VLOG(2) << "MCP7940N: ACK from master";
        ++reg_pointer_;
        send_byte_ = read_register(reg_pointer_);
        bit_count_ = 0;
        state_ = State::kSendingData;
        // First bit is driven on the next SCL falling edge.
      }
      break;

    case State::kIdle:
      break;
  }
}

void MCP7940N::drive_sda_bit() {
  const bool bit = ((send_byte_ >> (7 - bit_count_)) & 1) != 0;
  port_a_->provide_inputs(bit ? kSDAMask : 0, kSDAMask);
}

void MCP7940N::release_sda() { port_a_->provide_inputs(kSDAMask, kSDAMask); }

void MCP7940N::set_time_registers(const std::tm& time) {
  registers_[kRegSeconds] =
      (registers_[kRegSeconds] & kStartOscillator) | to_bcd(time.tm_sec);
  registers_[kRegMinutes] = to_bcd(time.tm_min);
  if ((registers_[kRegHours] & k12HourMode) != 0) {
    const int hour = time.tm_hour % 12 == 0 ? 12 : time.tm_hour % 12;
    registers_[kRegHours] =
        k12HourMode | (time.tm_hour >= 12 ? kPm : 0) | to_bcd(hour);
  } else {
    registers_[kRegHours] = to_bcd(time.tm_hour);
  }
  // The chip doesn't define which day is 1. We use Sunday.
  registers_[kRegWeekday] =
      (registers_[kRegWeekday] & ~0x07) | (time.tm_wday + 1);
  registers_[kRegDate] = to_bcd(time.tm_mday);
  const int year = time.tm_year % 100;
  registers_[kRegMonth] =
      (is_leap_year(year) ? kLeapYear : 0) | to_bcd(time.tm_mon + 1);
  registers_[kRegYear] = to_bcd(year);
}

void MCP7940N::advance_time() {
  const std::time_t now = clock_();
  const std::time_t elapsed = now - last_update_;
  last_update_ = now;
  if (elapsed <= 0 || (registers_[kRegSeconds] & kStartOscillator) == 0) {
    return;
  }

  std::tm time = {};
  time.tm_sec = from_bcd(registers_[kRegSeconds] & 0x7F);
  time.tm_min = from_bcd(registers_[kRegMinutes] & 0x7F);
  const uint8_t hours = registers_[kRegHours];
  if ((hours & k12HourMode) != 0) {
    time.tm_hour =
        from_bcd(hours & 0x1F) % 12 + ((hours & kPm) != 0 ? 12 : 0);
  } else {
    time.tm_hour = from_bcd(hours & 0x3F);
  }
  time.tm_mday = from_bcd(registers_[kRegDate] & 0x3F);
  time.tm_mon = from_bcd(registers_[kRegMonth] & 0x1F) - 1;
  time.tm_year = 100 + from_bcd(registers_[kRegYear]);
  // The weekday is an independent counter on the chip, it's not derived from
  // the date.
  const int weekday = (registers_[kRegWeekday] & 0x07) - 1;

  constexpr std::time_t kSecondsPerDay = 24 * 60 * 60;
  // The registers hold local time. Treating it as UTC here just means that
  // there are no daylight savings changes, which the chip doesn't have either.
  const std::time_t before = timegm(&time);
  const std::time_t after = before + elapsed;
  gmtime_r(&after, &time);
  const std::time_t days = after / kSecondsPerDay - before / kSecondsPerDay;
  time.tm_wday = static_cast<int>((weekday + 7 + days) % 7);
  set_time_registers(time);
}

uint8_t MCP7940N::read_register(uint8_t reg) const {
  if (reg >= sizeof(registers_)) {
    return 0;
  }
  uint8_t value = registers_[reg];
  if (reg == kRegWeekday &&
      (registers_[kRegSeconds] & kStartOscillator) != 0) {
    value |= kOscillatorRunning;
  }
  return value;
}

void MCP7940N::write_register(uint8_t reg, uint8_t value) {
  VLOG(2) << absl::StreamFormat("MCP7940N: write reg 0x%02X = 0x%02X", reg,
                                value);
  if (reg >= sizeof(registers_)) {
    return;
  }
  if (reg == kRegWeekday) {
    value &= ~kOscillatorRunning;  // read-only
  } else if (reg == kRegMonth) {
    // The leap year bit is read-only.
    value = (value & ~kLeapYear) | (registers_[kRegMonth] & kLeapYear);
  } else if (reg == kRegYear) {
    registers_[kRegMonth] = (registers_[kRegMonth] & ~kLeapYear) |
                            (is_leap_year(from_bcd(value)) ? kLeapYear : 0);
  }
  registers_[reg] = value;
}

}  // namespace eight_bit
