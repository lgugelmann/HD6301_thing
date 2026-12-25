#include "ioport.h"

#include <gtest/gtest.h>

namespace eight_bit {
namespace {

TEST(IOPortTest, OutputPinsReadBackTheOutputRegister) {
  IOPort port("test");
  // The outside drives all pins high before they are switched to outputs.
  port.provide_inputs(0xff);
  port.write_output_register(0b1010);
  port.write_data_direction_register(0b1111);
  EXPECT_EQ(port.read_input_register(), 0b11111010);
}

TEST(IOPortTest, InputPinsIgnoreTheOutputRegister) {
  IOPort port("test");
  port.write_output_register(0xff);
  port.write_data_direction_register(0);
  EXPECT_EQ(port.read_input_register(), 0);
}

TEST(IOPortTest, ProvideInputsOnlyChangesMaskedBits) {
  IOPort port("test");
  port.provide_inputs(0xff, 0b0101);
  EXPECT_EQ(port.read_input_register(), 0b0101);
}

}  // namespace
}  // namespace eight_bit
