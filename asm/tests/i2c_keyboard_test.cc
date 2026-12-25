// Tests the RTC / I2C code together with the keyboard interrupt handler. Both
// use port A of the 65C22: I2C for SCL/SDA, the keyboard to select whether it or
// the SD card drives port B.
//
// This runs the assembled ROM on an emulated CPU, 65C22, and RTC. Subroutines
// are called directly, see also fat16_test.cc.

#include <array>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status_matchers.h"
#include "address_space.h"
#include "cpu6301.h"
#include "gtest/gtest.h"
#include "mcp7940n.h"
#include "w65c22.h"

namespace eight_bit {
namespace {

using ::absl_testing::IsOk;

class I2cKeyboardTest : public ::testing::Test {
 protected:
  static constexpr uint16_t kIoBase = 0x7f20;
  static constexpr uint16_t kReturnAddress = 0x7700;
  static constexpr uint16_t kStackTop = 0x7600;
  static constexpr int kMaxCycles = 100'000;
  static constexpr uint8_t kI2cMask = 0x03;

  void SetUp() override {
    std::ifstream symbols(SYMBOLS_PATH);
    std::string address;
    std::string name;
    while (symbols >> address >> name) {
      symbols_[name] = std::stoul(address, nullptr, 16);
    }
    std::ifstream rom_file(ROM_PATH, std::ios::binary);
    std::vector<uint8_t> rom(std::istreambuf_iterator<char>(rom_file), {});
    ASSERT_FALSE(symbols_.empty());
    ASSERT_EQ(rom.size(), 0x8000);
    std::copy(rom.begin(), rom.end(), memory_.begin() + 0x8000);

    auto read = [this](uint16_t a) { return memory_[a]; };
    auto write = [this](uint16_t a, uint8_t v) { memory_[a] = v; };
    ASSERT_THAT(address_space_.register_read(0x0020, kIoBase - 1, read),
                IsOk());
    ASSERT_THAT(address_space_.register_write(0x0020, kIoBase - 1, write),
                IsOk());
    ASSERT_THAT(address_space_.register_read(0x8000, 0xffff, read), IsOk());

    auto cpu = Cpu6301::create(&address_space_);
    ASSERT_THAT(cpu, IsOk());
    cpu_ = std::move(*cpu);
    auto w65c22 = W65C22::Create(&address_space_, kIoBase, cpu_->get_irq());
    ASSERT_THAT(w65c22, IsOk());
    w65c22_ = std::move(*w65c22);
    cpu_->register_tick_callback([this] { w65c22_->tick(); });
    rtc_ = MCP7940N::create(w65c22_->port_a(), [this] { return now_; });

    Call("io_init");
    Call("i2c_init");
  }

  // Calls the subroutine `name` with interrupts disabled.
  void Call(const std::string& name) {
    ASSERT_TRUE(symbols_.contains(name)) << name;
    memory_[kStackTop] = kReturnAddress & 0xff;
    memory_[kStackTop - 1] = kReturnAddress >> 8;
    Cpu6301::CpuState state = cpu_->get_state();
    state.sp = kStackTop - 2;
    state.pc = symbols_[name];
    state.sr = 0xd0;  // I set
    cpu_->set_state(state);
    for (int i = 0; i < kMaxCycles; ++i) {
      if (cpu_->get_state().pc == kReturnAddress) return;
      cpu_->tick(1);
    }
    FAIL() << name << " did not return";
  }

  // Delivers one PS/2 byte and runs the interrupt handler for it.
  void ReceiveKeyboardByte(uint8_t data) {
    w65c22_->port_b()->provide_inputs(data);
    w65c22_->port_ca()->provide_inputs(W65C22::kCa1Mask, W65C22::kCa1Mask);
    w65c22_->port_ca()->provide_inputs(0, W65C22::kCa1Mask);
    ASSERT_TRUE(cpu_->get_irq()->has_interrupt());
    Call("io_irq");
    ASSERT_FALSE(cpu_->get_irq()->has_interrupt());
  }

  void ExpectRtcReadsHostTime() {
    std::tm expected = {};
    localtime_r(&now_, &expected);
    Call("rtc_get_time");
    auto bcd = [](int v) { return (v / 10) << 4 | v % 10; };
    EXPECT_EQ(memory_[symbols_["rtc_hours"]], bcd(expected.tm_hour));
    EXPECT_EQ(memory_[symbols_["rtc_minutes"]], bcd(expected.tm_min));
    EXPECT_EQ(memory_[symbols_["rtc_seconds"]], bcd(expected.tm_sec));
  }

  std::map<std::string, uint16_t> symbols_;
  std::array<uint8_t, 0x10000> memory_ = {};
  std::time_t now_ = 1'000'000'000;
  AddressSpace address_space_;
  std::unique_ptr<Cpu6301> cpu_;
  std::unique_ptr<W65C22> w65c22_;
  std::unique_ptr<MCP7940N> rtc_;
};

TEST_F(I2cKeyboardTest, ReadsTime) { ExpectRtcReadsHostTime(); }

TEST_F(I2cKeyboardTest, ReadsTimeAfterKeyPress) {
  ReceiveKeyboardByte(0x1c);
  EXPECT_EQ(w65c22_->port_a()->read_output_register() & kI2cMask, 0);
  ExpectRtcReadsHostTime();
}

}  // namespace
}  // namespace eight_bit
