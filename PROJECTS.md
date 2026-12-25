# Project list

Status as of 2026-12-25, after going over all schematics, layouts, GreenPAK
designs, the ROM, and the emulator. The IO board comes first, everything else is
independent of it.

How each issue was found:

- **[test]**: reproduced on the emulated CPU with a throwaway test
- **[tool]**: comes out of KiCad, the netlist, or the GreenPAK project files
- **[datasheet]**: the design contradicts the datasheet
- **[read]**: from reading the code or schematic only, not confirmed

Not checked: the logic inside the GreenPAK designs (only which signal is on which
pin), the Pico firmware, and anything on actual hardware.

## 1. IO board: before ordering the PCB

Schematic and layout:

- [ ] **Move the SD chip select input of U5 to a 5V pin.** CA2 of the 65C22 (5V)
  goes to IO13. IO7 to IO14 run off VDD2, which is 3.3V here, and the limit is
  0.3V above that. The note in the schematic that VDD2 pins are VDD tolerant is
  wrong. IO0 (pin 19) is free, on the 5V side, and what the existing GreenPAK
  design uses. **[datasheet]**
- [ ] **Decide on the 65C22 variant.** The IRQ output of the W65C22S also drives
  high, which fights the other boards on the shared open-drain IRQ line. Either
  use a W65C22N, or add a low-drop diode in series (cathode to the 65C22). Check
  which one is on the breadboard. **[datasheet]**
- [ ] Add a ~10k pull-up to 3.3V on SD_DO. Nothing drives it without a card, or
  while the card isn't selected, but the SD code relies on reading `$ff`.
  Consider the same for the unused DAT1/DAT2. **[read]**
- [ ] Consider a pull-up on CA2, so that the SD card isn't selected at random
  between reset and `spi_init`. **[read]**
- [ ] Fix the open courtyard outline of the battery holder BT1. **[tool]**
- [ ] Check that the PS/2 port lines up with the ports on the other boards. Open
  since the April 2025 routing commit.
- [ ] Remove the outdated TODO note from the schematic. The RTC is done.

GreenPAK designs. The pin assignments of all three don't match the schematic. For
all other boards they do. **[tool]**

- [ ] U1, `io_address_decoding`: A4 to A10 are on different pins. A4 is expected
  on IO8 and A5 to A10 on IO5 to IO0, but the board has A4 to A9 on IO5 to IO0
  and A10 on IO9. The chip select output is on IO7 instead of IO6.
- [ ] U3, `io_ps2`: PS/2 clock and data, SD_KBD_OE, and the keyboard IRQ are all
  on different pins. The design has the data bits on IO1 and IO8 to IO14, the
  board on IO5 and IO8 to IO14. Check their order too.
  PS/2 needs pull-ups on clock and data and there are none on the board, so
  enable the internal ones on the new pins.
- [ ] U5, `io_spi_delay`: made for the other chip package (STQFN, the board has
  TSSOP) and all signals are on different pins. The board also has the clear
  signal of the '595 on it, which has no counterpart in the design.
- [ ] Don't program the current files onto the new board: some outputs would end
  up on pins that other chips drive.

## 2. IO board: on the breadboard

- [ ] Find out whether the keyboard still stalls: run `w65c22_kbd` and type, also
  during SD card reads. The January 2026 fix in `io.inc` (CA1 flag no
  longer cleared by accident) may have solved it, but nothing confirms that.
- [ ] Order the RTC parts: MCP7940N-I/P and a 32.768 kHz crystal with ~6 pF
  load capacitance to match C9 and C10. The chip supports 6 to 9 pF, but 9 pF
  needs different capacitors. 12.5 pF is explicitly not recommended.
- [ ] Test the RTC, also while typing.

## 3. ROM bugs

- [ ] **A serial framing error can crash the machine.** `serial_irq` returns with
  `rts` instead of `rti` if there is no data, so it jumps to a garbage address.
  It also needs to clear the error by reading RDR. The wrong return is **[test]**,
  that a framing error gets there is **[read]**.
- [ ] **A failed I2C send breaks the keyboard and SD card switch.** After a NACK
  `i2c_send_byte` calls `i2c_stop` with the data byte in B instead of DDRA, which
  then ends up in DDRA. **[test]**
- [ ] **I2C reads can swallow a key press.** Reading port A clears a pending CA1
  interrupt. Only a problem if it arrives right then, or with interrupts off. In
  the first case the CPU might also see an interrupt without a source, which
  invokes the monitor. Use `IO_IRA_NH` in `i2c.inc`; the emulator needs to learn
  that register first. The same goes for the `aim` in `i2c_init`. **[test]**
- [ ] `rtc_init` resets the seconds and weekday each time, so the battery backup
  is of little use. Only set ST and VBATEN if they aren't set yet. **[test]**
- [ ] The RTC code ignores missing ACKs. Without a chip it shows `3F:FF:7F`.
- [ ] `spi_receive_block` always enables interrupts, so they are on during
  `file_init` already, before `start` means to enable them. **[read]**
- [ ] `sd_card_initialize` waits forever for a card that never becomes ready, and
  `wait_busy` for one that stays busy. This hangs the boot. **[read]**
- [ ] `file_close` and `file_read` accept the error codes of `file_open` (128 and
  up) as file descriptors, because they check with a signed branch. Closing one
  overwrites a byte of unrelated memory. `bhs` instead of `bge` should fix it.
  **[test]**
- [ ] `file_read` ignores errors from `fat_cluster_offset` and reads some
  arbitrary sector instead. **[read]**
- [ ] With NumLock on, keyboards send extra shift codes around the arrow keys,
  which `ps2_decoder` takes for actual shifts. **[read]**

## 4. FAT16

- [ ] Finish support for directories with more than one sector (in progress, not
  committed). `file_ls` and `find_dir_entry` need to go back to the first sector:
  after searching a large directory once, the next search starts from wherever
  the last one stopped. **[test]**
- [ ] Add tests with an SD card stub that returns different data per sector. The
  current one never changes the buffer, which is why they don't catch the above.
- [ ] Use more than one FAT sector (currently limits us to 254 clusters).
- [ ] Support cards with an MBR.
- [ ] Write support. Goal: persistent high scores in Snake.

## 5. New features

- [ ] RTC: routine and command to set the time, and show the date. Stop the
  oscillator while setting it, as per datasheet.
- [ ] Faster SD card reads, see `asm/README.md`.
- [ ] Monitor: `help` and memory hexdump commands.
- [ ] A common way to report errors.
- [ ] Selectable I/O (graphics, serial, keyboard).
- [ ] Graphics save / restore when entering and leaving the monitor.

## 6. Emulator

- [ ] 65C22: register 15 (port A without clearing CA1) is missing, and bit 7 of
  IER should read as 1. **[read]**
- [ ] TL16C2550: reading the interrupt ID register returns the wrong register
  (offset 1 instead of 2), and setting the baud rate sends the divisor out as
  MIDI data. **[read]**
- [ ] OPL3: the status register always reads 0, so its timers and their
  interrupts never fire. **[read]**
- [ ] Serial port: framing and overrun errors, to be able to test the crash above.
- [ ] Disassembler tests use fixed file names in the temp directory, so they fail
  at random with `ctest -j`. **[test]**

## 7. Next revisions of the other boards

These work, there is no rush. The bus connections of all boards are consistent.

- Programmer: pull-ups on all OE pins and D0 to D7. v1.0 needs these reworked
  onto it. Jumpers for the power rails, power filtering.
- Pico graphics: reset button, power-up problems, reads and interrupts.
- OPL3: I2C pull-ups for the GreenPAK, volume doesn't go all the way down.
- Design rule checks: 17 clearance violations on the programmer (down to 0.12 mm
  instead of 0.2 mm), 2 on the CPU board plus 3 overlapping courtyards, and the
  two 5V pins of the bus connector aren't connected to each other in
  `board_template`. **[tool]**

## 8. Cleanup

- [ ] Update the main README, it's very out of date.
- [ ] Move the GreenPAK designs next to their boards, add a README for each board.
- [ ] Rename `board`, remove the old `ft231x` programmer.
- [ ] Decide what to do with the old branches: `aitest` here, and
  `ai-generated-tests` and `fixture-tests` on emu.
