# Project list

Status as of 2026-12-25, after going over all schematics, layouts, GreenPAK
designs, the ROM, and the emulator. The IO board (hardware, GreenPAK logic,
timing, and the ROM code for it) was reviewed again on 2026-12-31. It comes first,
everything else is independent of it.

How each issue was found:

- **[test]**: reproduced on the emulated CPU with a throwaway test
- **[tool]**: comes out of KiCad, the netlist, or the GreenPAK project files
- **[datasheet]**: the design contradicts the datasheet
- **[read]**: from reading the code or schematic only, not confirmed

Not checked: the logic inside the GreenPAK designs of the other boards (only which
signal is on which pin), the Pico firmware, and anything on actual hardware.

## 1. IO board: before ordering the PCB

Schematic and layout:

- [ ] Print the board at 1:1 and check the battery holder (Linx BAT-HLD-001)
  against the real part. Its two drawings disagree about the pad positions. Also
  check the SD card socket, and that a coin cell slides in from the board edge
  without hitting the screw heads.
- [ ] Check that the PS/2 port lines up with the ports on the other boards. Open
  since the April 2025 routing commit.

GreenPAK designs. The pin assignments of all three don't match the schematic. For
all other boards they do. **[tool]**

- [ ] U1, `io_address_decoding`: A4 to A10 are on different pins. A4 is expected
  on IO8 and A5 to A10 on IO5 to IO0, but the board has A4 to A9 on IO5 to IO0
  and A10 on IO9. The chip select output is on IO7 instead of IO6.
- [ ] U3, `io_ps2`: PS/2 clock and data, SD_KBD_OE, and the keyboard IRQ are all
  on different pins. The design has the data bits on IO1 and IO8 to IO14, the
  board on IO5 and IO8 to IO14. Check their order too.
  PS/2 needs pull-ups on clock and data and there are none on the board, so
  enable the internal ones (10k) on the new pins, with Schmitt trigger inputs and
  the glitch filter on the clock.
  There aren't enough flip-flops to hold a finished byte (18 needed, 17
  available), so the ROM has to read it before the next one starts. Holding the
  PS/2 clock low until then would work, but only once the ROM reads every byte:
  the Pause key code doesn't.
- [ ] U5, `io_spi_delay`: made for the other chip package (STQFN, the board has
  TSSOP) and all signals are on different pins. The board also has the clear
  signal of the '595 on it, which has no counterpart in the design.
  Enable the internal pull-up on the SD chip select input (IO3, from CA2 of the
  65C22), so that the card isn't selected at random between reset and `spi_init`.
  It has to be 10k, the weaker ones may lose against the bus hold of the 65C22.
  **[datasheet]**
- [ ] U5: reset the bit counter while SD chip select is high. It has no reset now,
  so one stray clock shifts all bytes until the next power cycle. **[tool]**
- [ ] U5: keep SD_DI high while SD_DI_HIGH (IO0, from PA3 of the 65C22) is high,
  with the internal 10k pull-down on IO0. See the block read in the ROM section.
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
- [ ] Check that the 65C22 on the breadboard is a W65C22S running directly off the
  CPU clock. It wants clock edges below 5 ns, the HD6301 only promises 20 ns, so
  having seen it work is what we rely on. **[datasheet]**

First power-up of the IO board:

- [ ] Program U1 while the 65C22 is out of its socket. A blank U1 leaves the chip
  select of the 65C22 floating, so it could drive the data bus at any time.
  **[datasheet]**
- [ ] Optional: connect the reset on the CPU board first, see section 7.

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
- [ ] **Block reads send bytes that look like SD commands.** `spi_receive_block`
  sends its loop counter to the card, which includes a CMD12 (stop transmission).
  By the SD specification that can disturb the read. Set PA3 high during the
  loop, together with the U5 change. Without it: send $FF, which costs 3 more
  cycles per byte. **[datasheet]**
- [ ] `io_init` doesn't clear the interrupt flags or `io_timer1_callback`, and
  `io_irq` looks at flags of disabled interrupts too. A leftover timer 1 flag can
  jump to a random address. **[read]**
- [ ] `send_cmd58` takes a card that doesn't answer for a working SDHC card, and
  leaves the card selected if it reports an error. **[read]**
- [ ] SD card initialization runs at 500 kHz, the limit is 400 kHz. **[datasheet]**
- [ ] `clr IO_SR` accesses the shift register twice, as `clr` reads before it
  writes. Use a store in `spi_send_byte_00`. **[datasheet]**
- [ ] `i2c_init` doesn't free the bus if a reset interrupted the RTC halfway through
  a byte. Send 9 clocks. **[read]**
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
- [ ] RTC: use the MFP pin, which is on PA4 of the 65C22. Set it to a 1 Hz square
  wave or an alarm, and check it from a timer interrupt with `IO_IRA_NH`. Don't do
  I2C in the interrupt. `spi_init` overwrites the timer bits in the ACR, fix that
  first if this uses timer 1. The emulator needs to learn about MFP too.
- [ ] Faster SD card reads, see `asm/README.md`.
- [ ] Monitor: `help` and memory hexdump commands.
- [ ] A common way to report errors.
- [ ] Selectable I/O (graphics, serial, keyboard).
- [ ] Graphics save / restore when entering and leaving the monitor.

## 6. Emulator

- [ ] 65C22: register 15 (port A without clearing CA1) is missing, and bit 7 of
  IER should read as 1. **[read]**
- [ ] CPU: `clr` on a memory address doesn't do the read before the write that the
  real CPU does. **[datasheet]**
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

- [ ] **CPU board: the bus reset is never driven.** Power-up and the reset button only
  reset the CPU, so the 65C22 starts in a random state and can drive port B
  against the '595 until `io_init` runs. Add a Schottky diode from the bus reset
  (anode) to pin 2 of U1, the APX811 (cathode) in the next revision. The current
  board can be reworked with a 1N5711 from R2 to U1. That's optional, the
  breadboard runs without it. **[tool]**
- Programmer: pull-ups on all OE pins and D0 to D7. v1.0 needs these reworked
  onto it. Jumpers for the power rails, power filtering. There's also an idea for a
  bus monitor in its README.
- Pico graphics: reset button, power-up problems, reads and interrupts.
- OPL3: I2C pull-ups for the GreenPAK, volume doesn't go all the way down.
- Design rule checks: 17 clearance violations on the programmer (down to 0.12 mm
  instead of 0.2 mm), 2 on the CPU board plus 3 overlapping courtyards, and the
  two 5V pins of the bus connector aren't connected to each other in
  `board_template`. **[tool]**

## 8. Cleanup

- [ ] Move the GreenPAK designs next to their boards, add a README for each board
  and for `tools`.
- [ ] Rename `board`, remove the old `ft231_decoder` GreenPAK design.
- [ ] Decide what to do with the old branches: `aitest` here, and
  `ai-generated-tests` and `fixture-tests` on emu.
