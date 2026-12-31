// Unit tests for the FAT16 filesystem implementation (asm/include/file.inc).
//
// Strategy: load the assembled ROM into a flat 64 KB address space and call the
// assembly subroutines directly, by pointing PC at the entry point and pushing a
// sentinel return address onto the stack. The SD card and output functions are
// replaced, there is no hardware emulation involved.
//
// There are two kinds of tests:
// - Most tests of single functions prepare the buffers and variables in memory.
//   There is no card, sd_card_read_block returns success without reading
//   anything.
// - The `CardTest` ones run on a FAT16 formatted `FakeCard`. These start with
//   file_init and only use the public functions, like the monitor does.

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "absl/status/status_matchers.h"
#include "address_space.h"
#include "cpu6301.h"
#include "gtest/gtest.h"

namespace eight_bit {
namespace {

using ::absl_testing::IsOk;

// ─── Helpers ─────────────────────────────────────────────────────────────────

std::map<std::string, uint16_t> ParseSymbols(const char* path) {
  std::map<std::string, uint16_t> syms;
  std::ifstream f(path);
  std::string line;
  while (std::getline(f, line)) {
    if (line.size() < 5 || line[4] != ' ') continue;
    uint16_t addr =
        static_cast<uint16_t>(std::stoul(line.substr(0, 4), nullptr, 16));
    syms[line.substr(5)] = addr;
  }
  return syms;
}

std::vector<uint8_t> LoadBinary(const char* path) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) return {};
  auto size = f.tellg();
  f.seekg(0);
  std::vector<uint8_t> buf(static_cast<size_t>(size));
  f.read(reinterpret_cast<char*>(buf.data()), size);
  return buf;
}

// ─── Fake SD card ─────────────────────────────────────────────────────────────

// The contents of a FAT16 formatted SD card. The layout is:
//   sector 0: boot sector
//   sector 1: first FAT
//   sector 2: second FAT, not used by the code
//   sector 3: root directory
//   then the data region, starting with cluster 2
class FakeCard {
 public:
  using Sector = std::array<uint8_t, 512>;
  static constexpr int kEntriesPerSector = 16;
  static constexpr uint32_t kFatSector = 1;
  static constexpr uint32_t kRootSector = 3;
  static constexpr uint16_t kEndOfChain = 0xFFFF;

  explicit FakeCard(int sectors_per_cluster = 1, int root_sectors = 4)
      : sectors_per_cluster_(sectors_per_cluster),
        data_sector_(kRootSector + root_sectors) {
    Sector& boot = sectors_[0];
    Put16(boot, 0x0b, 512);
    boot[0x0d] = static_cast<uint8_t>(sectors_per_cluster);
    Put16(boot, 0x0e, kFatSector);  // reserved sectors
    boot[0x10] = 2;                 // FAT copies
    Put16(boot, 0x11, static_cast<uint16_t>(root_sectors * kEntriesPerSector));
    Put16(boot, 0x16, 1);  // sectors per FAT
    for (uint32_t i = kFatSector; i < data_sector_; ++i) sectors_[i].fill(0);
  }

  uint32_t ClusterSector(uint16_t cluster) const {
    return data_sector_ + (cluster - 2) * sectors_per_cluster_;
  }

  void SetFat(uint16_t cluster, uint16_t next) {
    Put16(sectors_[kFatSector], cluster * 2, next);
  }

  // Links the clusters in the FAT and makes them available for reading.
  void Allocate(const std::vector<uint16_t>& clusters) {
    for (size_t i = 0; i < clusters.size(); ++i) {
      if (clusters[i] < 256) {
        SetFat(clusters[i],
               i + 1 < clusters.size() ? clusters[i + 1] : kEndOfChain);
      }
      for (int j = 0; j < sectors_per_cluster_; ++j) {
        sectors_[ClusterSector(clusters[i]) + j].fill(0);
      }
    }
  }

  // Sets entry number `index` in the root directory.
  void SetRootEntry(int index, const std::string& name83, uint8_t attributes,
                    uint16_t cluster = 0, uint16_t size = 0) {
    SetEntry(kRootSector + index / kEntriesPerSector, index, name83, attributes,
             cluster, size);
  }

  // Sets entry number `index` in the directory stored in `clusters`.
  void SetDirEntry(const std::vector<uint16_t>& clusters, int index,
                   const std::string& name83, uint8_t attributes,
                   uint16_t cluster = 0, uint16_t size = 0) {
    const int sector = index / kEntriesPerSector;
    SetEntry(ClusterSector(clusters.at(sector / sectors_per_cluster_)) +
                 sector % sectors_per_cluster_,
             index, name83, attributes, cluster, size);
  }

  // Stores `data` in `clusters`, which need to be allocated.
  void SetFileData(const std::vector<uint16_t>& clusters,
                   const std::string& data) {
    for (size_t i = 0; i < data.size(); ++i) {
      const size_t sector = i / 512;
      sectors_.at(ClusterSector(clusters.at(sector / sectors_per_cluster_)) +
                  sector % sectors_per_cluster_)[i % 512] = data[i];
    }
  }

  // Makes reads of this sector fail.
  void Break(uint32_t sector) { broken_.insert(sector); }
  void Repair(uint32_t sector) { broken_.erase(sector); }

  // Returns nullptr if the read fails.
  const Sector* Read(uint32_t sector) const {
    if (broken_.contains(sector)) return nullptr;
    auto it = sectors_.find(sector);
    if (it == sectors_.end()) {
      ADD_FAILURE() << "Read of sector " << sector << ", which isn't in use";
      return nullptr;
    }
    return &it->second;
  }

 private:
  // Everything on disk is little-endian.
  static void Put16(Sector& sector, int offset, uint16_t value) {
    sector.at(offset) = value & 0xFF;
    sector.at(offset + 1) = value >> 8;
  }

  void SetEntry(uint32_t sector_number, int index, const std::string& name83,
                uint8_t attributes, uint16_t cluster, uint16_t size) {
    ASSERT_EQ(name83.size(), 11u) << name83;
    Sector& sector = sectors_.at(sector_number);
    const int offset = index % kEntriesPerSector * 32;
    std::copy(name83.begin(), name83.end(), sector.begin() + offset);
    sector[offset + 11] = attributes;
    Put16(sector, offset + 26, cluster);
    Put16(sector, offset + 28, size);
  }

  int sectors_per_cluster_;
  uint32_t data_sector_;
  std::map<uint32_t, Sector> sectors_;
  std::set<uint32_t> broken_;
};

// ─── Base fixture ─────────────────────────────────────────────────────────────

class Fat16Test : public ::testing::Test {
 protected:
  // Constants mirroring file.inc (kept in sync manually).
  static constexpr int kFdStructSize         = 11;
  static constexpr int kFdTableEntries       = 2;
  static constexpr int kFdStateOffset        = 0;
  static constexpr int kFdIoAddressOffset    = 1;
  static constexpr int kFdStartClusterOffset = 3;
  static constexpr int kFdStartSectorOffset  = 5;
  static constexpr int kFdFileSizeOffset     = 7;
  static constexpr int kFdReadPtrOffset      = 9;
  static constexpr uint8_t kFdStateOpen      = 0x01;

  static constexpr int kDirEntrySize          = 32;
  static constexpr int kDirEntryAttrOffset    = 11;
  static constexpr int kDirEntryClusterOffset = 26;  // little-endian
  static constexpr int kDirEntrySizeOffset    = 28;  // little-endian (32-bit)
  static constexpr uint8_t kAttrArchive       = 0x20;
  static constexpr uint8_t kAttrSubdir        = 0x10;
  static constexpr uint8_t kDeletedEntry      = 0xE5;

  // Stack and sentinel placement.  The sentinel is in user RAM; the stack
  // uses addresses in the I/O space range (unused as hardware in tests).
  static constexpr uint16_t kStackBase    = 0x7F00;
  static constexpr uint16_t kSentinelAddr = 0x7700;
  static constexpr int      kMaxInstructions = 5'000'000;

  // Fixed RAM areas for test strings and the I/O buffer used by file_open/read.
  static constexpr uint16_t kStringArea = 0x0400;
  static constexpr uint16_t kIoBuffer   = 0x3000;  // 512 bytes

  // ── SetUp ──────────────────────────────────────────────────────────────────

  void SetUp() override {
    auto syms     = ParseSymbols(SYMBOLS_PATH);
    auto rom_data = LoadBinary(ROM_PATH);
    ASSERT_FALSE(syms.empty())     << "Failed to load symbols: " SYMBOLS_PATH;
    ASSERT_FALSE(rom_data.empty()) << "Failed to load ROM: " ROM_PATH;

    auto sym = [&](const char* n) -> uint16_t {
      auto it = syms.find(n);
      EXPECT_NE(it, syms.end()) << "Symbol not found: " << n;
      return (it != syms.end()) ? it->second : 0u;
    };

    // FAT16 data variables (defined by reserve_system_memory in file.inc).
    // fat_current_dir_buffer is immediately before fat_dir_guard_byte.
    s_dir_buf_        = sym("fat_dir_guard_byte") - 512;
    s_dir_guard_      = sym("fat_dir_guard_byte");
    s_spc_            = sym("fat_sectors_per_cluster");
    s_spc_mask_       = sym("fat_sectors_per_cluster_mask");
    s_reserved_       = sym("fat_reserved_sectors");
    s_spf_            = sym("fat_sectors_per_fat");
    s_root_dir_       = sym("fat_root_dir_start_sector");
    s_data_start_     = sym("fat_data_start_sector");
    s_fat_buf_        = sym("fat_buffer");
    s_fat_buf_sector_ = sym("fat_buffer_sector");
    s_cur_dir_cluster_  = sym("fat_current_dir_cluster");
    s_cur_dir_sec_idx_  = sym("fat_current_dir_sector_idx");
    s_fd_table_       = sym("fd_table");
    s_sd_blk_addr_    = sym("sd_card_block_address");
    s_sd_io_addr_     = sym("sd_card_io_buffer_address");

    // Subroutine entry points.
    s_file_init_  = sym("file_init");
    s_file_open_  = sym("file_open");
    s_file_close_ = sym("file_close");
    s_file_read_  = sym("file_read");
    s_file_at_eof_= sym("file_at_eof");
    s_clu2sec_         = sym("fat_cluster_to_sector");
    s_clu_offset_      = sym("fat_cluster_offset");
    s_load_next_dir_   = sym("fat_load_next_dir_sector");
    s_find_dir_        = sym("find_dir_entry");
    s_validate_        = sym("validate_name");
    s_file_ls_         = sym("file_ls");
    s_file_cd_         = sym("file_cd");
    s_file_cd_cluster_ = sym("file_cd_cluster");
    s_sd_read_    = sym("sd_card_read_block");
    s_sd_init_    = sym("sd_card_initialize");
    s_putstring_  = sym("putstring");
    s_putchar_    = sym("putchar");
    s_put_nl_     = sym("put_newline");

    // Build flat 64 KB memory and wire it into AddressSpace.
    mem_.fill(0);
    memory_ = std::make_unique<AddressSpace>();
    ASSERT_THAT(memory_->register_read(0x0020, 0xffff,
                    [this](uint16_t a) { return mem_[a]; }),
                IsOk());
    ASSERT_THAT(memory_->register_write(0x0020, 0xffff,
                    [this](uint16_t a, uint8_t v) { mem_[a] = v; }),
                IsOk());

    // Load the ROM binary at 0x8000 (covers 0x8000–0xFFFF, 32 KB).
    constexpr uint16_t kRomBase = 0x8000;
    for (size_t i = 0; i < rom_data.size() && i < 0x8000u; ++i)
      mem_[kRomBase + i] = rom_data[i];

    // Stub SD card and output functions.
    // sd_card_read_block                → LDAA #result (0x86) + RTS (0x39)
    // sd_card_initialize                → CLRA (0x4F) + RTS (0x39)
    // putstring / putchar / put_newline → RTS (0x39)
    // Run() does the actual work when it gets to one of these.
    mem_[s_sd_read_]     = 0x86;
    mem_[s_sd_read_ + 1] = 0;
    mem_[s_sd_read_ + 2] = 0x39;
    mem_[s_sd_init_]    = 0x4F; mem_[s_sd_init_    + 1] = 0x39;
    mem_[s_putstring_]  = 0x39;
    mem_[s_putchar_]    = 0x39;
    mem_[s_put_nl_]     = 0x39;

    cpu_ = Cpu6301::create(memory_.get()).value();
  }

  // ── Subroutine execution ───────────────────────────────────────────────────

  // Run the subroutine at `pc` with the given initial registers.
  // A synthetic return address (kSentinelAddr) is pre-placed on the stack so
  // that the subroutine's RTS returns to the sentinel, terminating the loop.
  // Returns true if the subroutine returned within kMaxInstructions.
  bool Run(uint16_t pc, uint8_t a = 0, uint8_t b = 0, uint16_t x = 0) {
    // HD6301 RTS: SP++; PCH = mem[SP]; SP++; PCL = mem[SP].
    // Place sentinel so that mem[init_SP+1] = sentinel_hi,
    //                         mem[init_SP+2] = sentinel_lo.
    uint16_t sp = kStackBase;
    mem_[sp] = kSentinelAddr & 0xFF;   // PCL at kStackBase
    sp--;
    mem_[sp] = kSentinelAddr >> 8;     // PCH at kStackBase-1
    sp--;                               // SP = kStackBase-2, as after a JSR

    Cpu6301::CpuState s{};
    s.a  = a;
    s.b  = b;
    s.x  = x;
    s.sp = sp;
    s.pc = pc;
    s.sr = 0xC0;  // standard default
    cpu_->set_state(s);

    for (int i = 0; i < kMaxInstructions; ++i) {
      const Cpu6301::CpuState state = cpu_->get_state();
      if (state.pc == kSentinelAddr) {
        EXPECT_EQ(state.sp, kStackBase) << "Unbalanced stack";
        return true;
      }
      HandleStubs(state);
      cpu_->tick(1);  // Always runs one full instruction
    }
    return false;
  }

  // Does what the replaced functions would do.
  void HandleStubs(const Cpu6301::CpuState& state) {
    if (state.pc == s_sd_read_) {
      const uint32_t sector = M16(s_sd_blk_addr_) << 16 | M16(s_sd_blk_addr_ + 2);
      sectors_read_.push_back(sector);
      if (card_ == nullptr) return;
      const FakeCard::Sector* data = card_->Read(sector);
      mem_[s_sd_read_ + 1] = data == nullptr ? 1 : 0;  // The return value
      if (data != nullptr) {
        std::copy(data->begin(), data->end(),
                  mem_.begin() + M16(s_sd_io_addr_));
      }
    } else if (state.pc == s_putchar_) {
      output_ += static_cast<char>(state.a);
    } else if (state.pc == s_putstring_) {
      for (uint16_t p = state.x; mem_[p] != 0; ++p) {
        output_ += static_cast<char>(mem_[p]);
      }
    } else if (state.pc == s_put_nl_) {
      output_ += '\n';
    }
  }

  Cpu6301::CpuState State() const { return cpu_->get_state(); }
  bool     ZFlag() const { return Cpu6301::StatusRegister(State().sr).Z != 0; }
  uint8_t  A()     const { return State().a; }
  uint8_t  B()     const { return State().b; }
  uint16_t X()     const { return State().x; }

  // ── Memory helpers (HD6301 stores 16-bit values big-endian) ───────────────

  uint8_t  M8(uint16_t addr)  const { return mem_[addr]; }
  uint16_t M16(uint16_t addr) const {
    return static_cast<uint16_t>((mem_[addr] << 8) | mem_[addr + 1]);
  }
  void W8(uint16_t addr, uint8_t v) { mem_[addr] = v; }
  void W16(uint16_t addr, uint16_t v) {
    mem_[addr] = v >> 8; mem_[addr + 1] = v & 0xFF;
  }

  // ── FD table helpers ───────────────────────────────────────────────────────
  // 16-bit fields within the FD struct are stored big-endian.

  uint16_t FdBase(int fd) const {
    return static_cast<uint16_t>(s_fd_table_ + fd * kFdStructSize);
  }
  void     SetFdState(int fd, uint8_t v)    { W8(FdBase(fd)  + kFdStateOffset,    v); }
  void     SetFdIoAddr(int fd, uint16_t v)  { W16(FdBase(fd) + kFdIoAddressOffset, v); }
  void     SetFdStartCluster(int fd, uint16_t v) { W16(FdBase(fd) + kFdStartClusterOffset, v); }
  void     SetFdStartSector(int fd, uint16_t v)  { W16(FdBase(fd) + kFdStartSectorOffset,  v); }
  void     SetFdSize(int fd, uint16_t v)    { W16(FdBase(fd) + kFdFileSizeOffset,   v); }
  void     SetFdReadPtr(int fd, uint16_t v) { W16(FdBase(fd) + kFdReadPtrOffset,    v); }
  uint8_t  GetFdState(int fd)    const { return M8(FdBase(fd)  + kFdStateOffset);    }
  uint16_t GetFdSize(int fd)     const { return M16(FdBase(fd) + kFdFileSizeOffset); }
  uint16_t GetFdReadPtr(int fd)  const { return M16(FdBase(fd) + kFdReadPtrOffset);  }

  // ── Directory buffer helpers ───────────────────────────────────────────────
  // Directory entries on-disk (and in fat_current_dir_buffer) use little-endian
  // for cluster and size fields.

  uint16_t DirAddr(int slot) const {
    return static_cast<uint16_t>(s_dir_buf_ + slot * kDirEntrySize);
  }
  // name83: exactly 11 chars — 8-char name + 3-char ext, space-padded, no dot.
  void SetDirEntry(int slot, const char* name83, uint8_t attr,
                   uint16_t cluster, uint16_t size) {
    uint16_t b = DirAddr(slot);
    for (int i = 0; i < 11; ++i) mem_[b + i] = static_cast<uint8_t>(name83[i]);
    mem_[b + kDirEntryAttrOffset] = attr;
    mem_[b + kDirEntryClusterOffset]     = cluster & 0xFF;  // LE
    mem_[b + kDirEntryClusterOffset + 1] = cluster >> 8;
    mem_[b + kDirEntrySizeOffset]        = size & 0xFF;     // LE 32-bit
    mem_[b + kDirEntrySizeOffset + 1]    = size >> 8;
    mem_[b + kDirEntrySizeOffset + 2]    = 0;
    mem_[b + kDirEntrySizeOffset + 3]    = 0;
  }
  void TerminateDir(int slot) { mem_[DirAddr(slot)] = 0x00; }
  void MarkDeleted(int slot)  { mem_[DirAddr(slot)] = kDeletedEntry; }
  void ClearDirBuf() {
    std::fill(mem_.begin() + s_dir_buf_, mem_.begin() + s_dir_buf_ + 512, 0);
    mem_[s_dir_guard_] = 0;
  }

  // ── String helper ──────────────────────────────────────────────────────────

  // Write a null-terminated string at kStringArea and return its address.
  uint16_t Str(const char* s) {
    uint16_t addr = kStringArea;
    for (size_t i = 0; i <= std::strlen(s); ++i)
      mem_[addr + i] = static_cast<uint8_t>(s[i]);
    return addr;
  }

  // ── Common BPB global setup ────────────────────────────────────────────────

  void SetBpbDefaults(uint16_t data_start = 35, uint8_t spc = 1) {
    W8(s_spc_,             spc);
    W8(s_spc_mask_,        static_cast<uint8_t>(spc > 1 ? spc - 1 : 0));
    W16(s_reserved_,       1);
    W16(s_spf_,            1);
    W16(s_root_dir_,       3);
    W16(s_data_start_,     data_start);
    W8(s_fat_buf_sector_,  0xFF);  // no FAT sector cached
    mem_[s_dir_guard_]   = 0;
  }

  // ── Members ────────────────────────────────────────────────────────────────

  std::array<uint8_t, 65536> mem_{};
  std::unique_ptr<AddressSpace> memory_;
  std::unique_ptr<Cpu6301> cpu_;

  // The inserted card. Reads succeed without doing anything if there is none.
  std::unique_ptr<FakeCard> card_;
  // All sectors that were read so far.
  std::vector<uint32_t> sectors_read_;
  // Everything that was printed.
  std::string output_;

  // Symbol addresses, resolved in SetUp.
  uint16_t s_dir_buf_, s_dir_guard_;
  uint16_t s_spc_, s_spc_mask_, s_reserved_, s_spf_, s_root_dir_, s_data_start_;
  uint16_t s_fat_buf_, s_fat_buf_sector_;
  uint16_t s_cur_dir_cluster_, s_cur_dir_sec_idx_;
  uint16_t s_fd_table_, s_sd_blk_addr_, s_sd_io_addr_;
  uint16_t s_file_init_, s_file_open_, s_file_close_, s_file_read_, s_file_at_eof_;
  uint16_t s_clu2sec_, s_clu_offset_, s_load_next_dir_;
  uint16_t s_find_dir_, s_validate_;
  uint16_t s_file_ls_, s_file_cd_, s_file_cd_cluster_;
  uint16_t s_sd_read_, s_sd_init_;
  uint16_t s_putstring_, s_putchar_, s_put_nl_;
};

// ═══════════════════════════════════════════════════════════════════════════════
// fat_cluster_to_sector
// Contract: sector = fat_data_start_sector + (cluster - 2) * fat_sectors_per_cluster
//           Result returned in D (A:B) and written to sd_card_block_address[2:3].
//           sd_card_block_address[0:1] are always cleared to 0.
// ═══════════════════════════════════════════════════════════════════════════════

class ClusterToSectorTest : public Fat16Test {
 protected:
  void SetUp() override {
    Fat16Test::SetUp();
    SetBpbDefaults();
  }
  uint16_t ResultD() const { return static_cast<uint16_t>((A() << 8) | B()); }
  uint16_t BlockAddrLo() const { return M16(s_sd_blk_addr_ + 2); }
};

TEST_F(ClusterToSectorTest, Cluster2IsAlwaysDataStartSector) {
  W16(s_data_start_, 100); W8(s_spc_, 1);
  ASSERT_TRUE(Run(s_clu2sec_, 0, 0, /*x=cluster*/2));
  EXPECT_EQ(ResultD(), 100u);
  EXPECT_EQ(BlockAddrLo(), 100u);
}

TEST_F(ClusterToSectorTest, Cluster3OneSectorPerCluster) {
  W16(s_data_start_, 100); W8(s_spc_, 1);
  ASSERT_TRUE(Run(s_clu2sec_, 0, 0, /*x=*/3));
  EXPECT_EQ(ResultD(), 101u);
}

TEST_F(ClusterToSectorTest, Cluster5OneSectorPerCluster) {
  W16(s_data_start_, 100); W8(s_spc_, 1);
  ASSERT_TRUE(Run(s_clu2sec_, 0, 0, /*x=*/5));
  // (5-2)*1 + 100 = 103
  EXPECT_EQ(ResultD(), 103u);
  EXPECT_EQ(BlockAddrLo(), 103u);
}

TEST_F(ClusterToSectorTest, Cluster5FourSectorsPerCluster) {
  W16(s_data_start_, 100); W8(s_spc_, 4);
  ASSERT_TRUE(Run(s_clu2sec_, 0, 0, /*x=*/5));
  // (5-2)*4 + 100 = 112
  EXPECT_EQ(ResultD(), 112u);
}

TEST_F(ClusterToSectorTest, Cluster5EightSectorsPerCluster) {
  W16(s_data_start_, 200); W8(s_spc_, 8);
  ASSERT_TRUE(Run(s_clu2sec_, 0, 0, /*x=*/5));
  // (5-2)*8 + 200 = 224
  EXPECT_EQ(ResultD(), 224u);
}

TEST_F(ClusterToSectorTest, UpperTwoBytesOfBlockAddressAreZero) {
  // Pre-fill block address with garbage; upper bytes must be cleared.
  mem_[s_sd_blk_addr_]     = 0xFF;
  mem_[s_sd_blk_addr_ + 1] = 0xFF;
  mem_[s_sd_blk_addr_ + 2] = 0xFF;
  mem_[s_sd_blk_addr_ + 3] = 0xFF;
  W16(s_data_start_, 100); W8(s_spc_, 1);
  ASSERT_TRUE(Run(s_clu2sec_, 0, 0, /*x=*/3));
  EXPECT_EQ(M8(s_sd_blk_addr_),     0x00u);
  EXPECT_EQ(M8(s_sd_blk_addr_ + 1), 0x00u);
}

TEST_F(ClusterToSectorTest, Cluster254MaximumSupported) {
  W16(s_data_start_, 50); W8(s_spc_, 1);
  ASSERT_TRUE(Run(s_clu2sec_, 0, 0, /*x=*/254));
  // (254-2)*1 + 50 = 302
  EXPECT_EQ(ResultD(), 302u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// validate_name
// Contract: Z=1 if string at X is null-terminated within 12 bytes; Z=0 otherwise.
//           X is preserved.
// ═══════════════════════════════════════════════════════════════════════════════

class ValidateNameTest : public Fat16Test {};

TEST_F(ValidateNameTest, EmptyStringIsValid) {
  ASSERT_TRUE(Run(s_validate_, 0, 0, Str("")));
  EXPECT_TRUE(ZFlag());
}

TEST_F(ValidateNameTest, ShortNameIsValid) {
  ASSERT_TRUE(Run(s_validate_, 0, 0, Str("A.B")));
  EXPECT_TRUE(ZFlag());
}

TEST_F(ValidateNameTest, MaximumLength12CharsIsValid) {
  // "LONGTEST.TXT" = 12 chars, null at byte 12.
  ASSERT_TRUE(Run(s_validate_, 0, 0, Str("LONGTEST.TXT")));
  EXPECT_TRUE(ZFlag());
}

TEST_F(ValidateNameTest, ThirteenCharsWithoutNullIsInvalid) {
  // 13 printable chars, no null in first 12 bytes.
  ASSERT_TRUE(Run(s_validate_, 0, 0, Str("TOOLONGNAMES.")));
  EXPECT_FALSE(ZFlag());
}

TEST_F(ValidateNameTest, ElevenCharsIsValid) {
  ASSERT_TRUE(Run(s_validate_, 0, 0, Str("12345678.AB")));
  EXPECT_TRUE(ZFlag());
}

TEST_F(ValidateNameTest, XRegisterPreservedOnReturn) {
  uint16_t addr = Str("TEST");
  ASSERT_TRUE(Run(s_validate_, 0, 0, addr));
  EXPECT_EQ(X(), addr);
}

// ═══════════════════════════════════════════════════════════════════════════════
// find_dir_entry
// Contract: searches fat_current_dir_buffer for an entry whose 8.3 name matches
// the null-terminated string in X and whose attr & A is non-zero.
// Returns: X = address of matching entry, or X = 0 if not found.
// ═══════════════════════════════════════════════════════════════════════════════

class FindDirEntryTest : public Fat16Test {
 protected:
  void SetUp() override {
    Fat16Test::SetUp();
    ClearDirBuf();
  }
};

TEST_F(FindDirEntryTest, FindsExactMatch) {
  SetDirEntry(0, "TEST    TXT", kAttrArchive, 5, 512);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("TEST.TXT")));
  EXPECT_EQ(X(), DirAddr(0));
}

TEST_F(FindDirEntryTest, ReturnsZeroWhenNotFound) {
  SetDirEntry(0, "OTHER   TXT", kAttrArchive, 5, 512);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("MISSING.TXT")));
  EXPECT_EQ(X(), 0u);
}

TEST_F(FindDirEntryTest, SkipsDeletedEntry) {
  SetDirEntry(0, "TEST    TXT", kAttrArchive, 5, 512);
  MarkDeleted(0);
  SetDirEntry(1, "TEST    TXT", kAttrArchive, 7, 256);
  TerminateDir(2);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("TEST.TXT")));
  EXPECT_EQ(X(), DirAddr(1));
}

TEST_F(FindDirEntryTest, FindsSubdirectory) {
  SetDirEntry(0, "MYDIR      ", kAttrSubdir, 10, 0);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrSubdir, 0, Str("MYDIR")));
  EXPECT_EQ(X(), DirAddr(0));
}

TEST_F(FindDirEntryTest, AttributeMismatchNotFound) {
  // Entry has subdir attribute; searching for archive should not match.
  SetDirEntry(0, "TEST    TXT", kAttrSubdir, 5, 0);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("TEST.TXT")));
  EXPECT_EQ(X(), 0u);
}

TEST_F(FindDirEntryTest, MatchesSecondEntry) {
  SetDirEntry(0, "FILE1   TXT", kAttrArchive, 5, 100);
  SetDirEntry(1, "FILE2   TXT", kAttrArchive, 6, 200);
  TerminateDir(2);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("FILE2.TXT")));
  EXPECT_EQ(X(), DirAddr(1));
}

TEST_F(FindDirEntryTest, FilenameWithNoExtension) {
  SetDirEntry(0, "MAKEFILE   ", kAttrArchive, 3, 0);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("MAKEFILE")));
  EXPECT_EQ(X(), DirAddr(0));
}

TEST_F(FindDirEntryTest, SingleCharName) {
  SetDirEntry(0, "A       TXT", kAttrArchive, 3, 0);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("A.TXT")));
  EXPECT_EQ(X(), DirAddr(0));
}

TEST_F(FindDirEntryTest, CaseSensitive) {
  // FAT16 stores uppercase names; lowercase search should not match.
  SetDirEntry(0, "TEST    TXT", kAttrArchive, 5, 100);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("test.txt")));
  EXPECT_EQ(X(), 0u);
}

TEST_F(FindDirEntryTest, ExtensionOnlyDiffers) {
  SetDirEntry(0, "TEST    BIN", kAttrArchive, 5, 100);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("TEST.TXT")));
  EXPECT_EQ(X(), 0u);
}

TEST_F(FindDirEntryTest, DotEntry) {
  SetDirEntry(0, ".          ", kAttrSubdir, 0, 0);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrSubdir, 0, Str(".")));
  EXPECT_EQ(X(), DirAddr(0));
}

TEST_F(FindDirEntryTest, DotDotEntry) {
  SetDirEntry(0, "..         ", kAttrSubdir, 0, 0);
  TerminateDir(1);
  ASSERT_TRUE(Run(s_find_dir_, kAttrSubdir, 0, Str("..")));
  EXPECT_EQ(X(), DirAddr(0));
}

TEST_F(FindDirEntryTest, GuardByteStopsSearchAtBufferEnd) {
  // Fill all 16 slots with non-matching entries; the guard byte terminates.
  for (int i = 0; i < 16; ++i)
    SetDirEntry(i, "OTHER   TXT", kAttrArchive, static_cast<uint16_t>(i + 2), 0);
  // Guard byte is already 0 from ClearDirBuf.
  ASSERT_TRUE(Run(s_find_dir_, kAttrArchive, 0, Str("NOTHERE.TXT")));
  EXPECT_EQ(X(), 0u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// file_close
// Contract: zeroes the state byte of the FD entry identified by A.
//           A >= FD_TABLE_ENTRIES is silently ignored.
// ═══════════════════════════════════════════════════════════════════════════════

class FileCloseTest : public Fat16Test {};

TEST_F(FileCloseTest, CloseFd0ClearsStateByte) {
  SetFdState(0, kFdStateOpen);
  ASSERT_TRUE(Run(s_file_close_, /*a=fd*/0));
  EXPECT_EQ(GetFdState(0), 0x00u);
}

TEST_F(FileCloseTest, CloseFd1ClearsStateByte) {
  SetFdState(1, kFdStateOpen);
  ASSERT_TRUE(Run(s_file_close_, /*a=fd*/1));
  EXPECT_EQ(GetFdState(1), 0x00u);
}

TEST_F(FileCloseTest, CloseFd0DoesNotAffectFd1) {
  SetFdState(0, kFdStateOpen);
  SetFdState(1, kFdStateOpen);
  ASSERT_TRUE(Run(s_file_close_, /*a=fd*/0));
  EXPECT_EQ(GetFdState(1), kFdStateOpen);
}

TEST_F(FileCloseTest, CloseFd1DoesNotAffectFd0) {
  SetFdState(0, kFdStateOpen);
  SetFdState(1, kFdStateOpen);
  ASSERT_TRUE(Run(s_file_close_, /*a=fd*/1));
  EXPECT_EQ(GetFdState(0), kFdStateOpen);
}

TEST_F(FileCloseTest, InvalidFdIsIgnored) {
  SetFdState(0, kFdStateOpen);
  SetFdState(1, kFdStateOpen);
  ASSERT_TRUE(Run(s_file_close_, /*a=fd*/2));
  EXPECT_EQ(GetFdState(0), kFdStateOpen);
  EXPECT_EQ(GetFdState(1), kFdStateOpen);
}

TEST_F(FileCloseTest, CloseAlreadyClosedFdIsIdempotent) {
  SetFdState(0, 0x00);
  ASSERT_TRUE(Run(s_file_close_, /*a=fd*/0));
  EXPECT_EQ(GetFdState(0), 0x00u);
}

TEST_F(FileCloseTest, FdNumberAtMaxBoundaryIsIgnored) {
  // A = 0xFF is beyond FD_TABLE_ENTRIES (2); must be a no-op.
  SetFdState(0, kFdStateOpen);
  SetFdState(1, kFdStateOpen);
  ASSERT_TRUE(Run(s_file_close_, /*a=fd*/0xFF));
  EXPECT_EQ(GetFdState(0), kFdStateOpen);
  EXPECT_EQ(GetFdState(1), kFdStateOpen);
}

// ═══════════════════════════════════════════════════════════════════════════════
// file_at_eof
// Contract: sets Z if read_ptr == file_size for the FD given in A.
//           All registers (A, B, X) are preserved.
// ═══════════════════════════════════════════════════════════════════════════════

class FileAtEofTest : public Fat16Test {};

TEST_F(FileAtEofTest, AtEofWhenReadPtrEqualsFileSize) {
  SetFdState(0, kFdStateOpen);
  SetFdSize(0, 0x0400);
  SetFdReadPtr(0, 0x0400);
  ASSERT_TRUE(Run(s_file_at_eof_, /*a=fd*/0));
  EXPECT_TRUE(ZFlag());
}

TEST_F(FileAtEofTest, NotAtEofWhenReadPtrBelowFileSize) {
  SetFdState(0, kFdStateOpen);
  SetFdSize(0, 0x0400);
  SetFdReadPtr(0, 0x0200);
  ASSERT_TRUE(Run(s_file_at_eof_, /*a=fd*/0));
  EXPECT_FALSE(ZFlag());
}

TEST_F(FileAtEofTest, ZeroLengthFileIsAtEof) {
  SetFdState(0, kFdStateOpen);
  SetFdSize(0, 0x0000);
  SetFdReadPtr(0, 0x0000);
  ASSERT_TRUE(Run(s_file_at_eof_, /*a=fd*/0));
  EXPECT_TRUE(ZFlag());
}

TEST_F(FileAtEofTest, RegistersPreserved) {
  SetFdState(0, kFdStateOpen);
  SetFdSize(0, 0x0200);
  SetFdReadPtr(0, 0x0200);
  ASSERT_TRUE(Run(s_file_at_eof_, /*a=fd*/0, /*b=*/0x42, /*x=*/0x1234));
  EXPECT_EQ(A(),    0x00u);
  EXPECT_EQ(B(),    0x42u);
  EXPECT_EQ(X(), 0x1234u);
}

TEST_F(FileAtEofTest, Fd1AtEof) {
  SetFdState(1, kFdStateOpen);
  SetFdSize(1, 0x0800);
  SetFdReadPtr(1, 0x0800);
  ASSERT_TRUE(Run(s_file_at_eof_, /*a=fd*/1));
  EXPECT_TRUE(ZFlag());
}

TEST_F(FileAtEofTest, Fd1NotAtEof) {
  SetFdState(1, kFdStateOpen);
  SetFdSize(1, 0x0800);
  SetFdReadPtr(1, 0x0200);
  ASSERT_TRUE(Run(s_file_at_eof_, /*a=fd*/1));
  EXPECT_FALSE(ZFlag());
}

// ═══════════════════════════════════════════════════════════════════════════════
// fat_cluster_offset
// Contract: from start cluster X, hop A times through the FAT chain.
//           Returns final cluster in X, A=0 on success.
//           Tests pre-populate fat_buffer with chain data and mark it loaded
//           (fat_buffer_sector = 0) to bypass the SD card read.
// ═══════════════════════════════════════════════════════════════════════════════

class ClusterOffsetTest : public Fat16Test {
 protected:
  void SetUp() override {
    Fat16Test::SetUp();
    SetBpbDefaults();
    // Mark FAT sector 0 as already loaded so no SD read is triggered.
    W8(s_fat_buf_sector_, 0x00);
  }

  // Write the FAT entry for `cluster` to point to `next` (little-endian 16-bit).
  void SetFatEntry(uint8_t cluster, uint16_t next) {
    uint16_t off = static_cast<uint16_t>(s_fat_buf_ + cluster * 2);
    mem_[off]     = next & 0xFF;
    mem_[off + 1] = next >> 8;
  }
};

TEST_F(ClusterOffsetTest, ZeroHopsReturnsStartCluster) {
  // Set an end-of-chain marker so the loop terminates if entered.
  SetFatEntry(5, 0xFFFF);
  ASSERT_TRUE(Run(s_clu_offset_, /*a=hops*/0, 0, /*x=start*/5));
  // Expects the start cluster (5) when no hops are requested.
  EXPECT_EQ(X(), 5u);
  EXPECT_EQ(A(), 0u);
}

TEST_F(ClusterOffsetTest, OneHopFollowsOneLink) {
  SetFatEntry(5, 6);
  SetFatEntry(6, 0xFFFF);
  ASSERT_TRUE(Run(s_clu_offset_, /*a=hops*/1, 0, /*x=start*/5));
  EXPECT_EQ(X(), 6u);
  EXPECT_EQ(A(), 0u);
}

TEST_F(ClusterOffsetTest, TwoHopsFollowsTwoLinks) {
  SetFatEntry(5, 6);
  SetFatEntry(6, 7);
  SetFatEntry(7, 0xFFFF);
  ASSERT_TRUE(Run(s_clu_offset_, /*a=hops*/2, 0, /*x=start*/5));
  EXPECT_EQ(X(), 7u);
  EXPECT_EQ(A(), 0u);
}

TEST_F(ClusterOffsetTest, ClusterAbove254ReturnsError) {
  // Cluster 255 exceeds the maximum supported value (254).
  ASSERT_TRUE(Run(s_clu_offset_, /*a=*/0, 0, /*x=*/255));
  EXPECT_GT(A(), 127u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// file_open
// Contract: finds a free FD, locates the named file in the current directory,
//           populates the FD struct, and returns the FD number in A (<=127).
//           Returns A=128 (not found), A=129 (no free FD) on error.
// ═══════════════════════════════════════════════════════════════════════════════

class FileOpenTest : public Fat16Test {
 protected:
  void SetUp() override {
    Fat16Test::SetUp();
    SetBpbDefaults();
    ClearDirBuf();
    // Clear FD table.
    std::fill(mem_.begin() + s_fd_table_,
              mem_.begin() + s_fd_table_ + kFdTableEntries * kFdStructSize,
              uint8_t{0});
  }

  // Call file_open with X=name and D=kIoBuffer; return A on completion.
  uint8_t Open(const char* name) {
    EXPECT_TRUE(Run(s_file_open_,
                    static_cast<uint8_t>(kIoBuffer >> 8),
                    static_cast<uint8_t>(kIoBuffer & 0xFF),
                    Str(name)));
    return A();
  }
};

TEST_F(FileOpenTest, OpenExistingFileAllocatesFd0) {
  SetDirEntry(0, "TEST    TXT", kAttrArchive, 2, 1024);
  TerminateDir(1);
  uint8_t fd = Open("TEST.TXT");
  EXPECT_LE(fd, 127u) << "Success: FD number must be <=127";
  EXPECT_EQ(fd, 0u)   << "FD 0 should be the first allocated";
}

TEST_F(FileOpenTest, FileNotFoundReturns128) {
  TerminateDir(0);
  EXPECT_EQ(Open("MISSING.TXT"), 128u);
}

TEST_F(FileOpenTest, NoFreeFdReturns129) {
  SetFdState(0, kFdStateOpen);
  SetFdState(1, kFdStateOpen);
  SetDirEntry(0, "TEST    TXT", kAttrArchive, 2, 512);
  TerminateDir(1);
  EXPECT_EQ(Open("TEST.TXT"), 129u);
}

TEST_F(FileOpenTest, SecondOpenWhenFd0InUseAllocatesFd1) {
  SetFdState(0, kFdStateOpen);  // FD 0 occupied
  SetDirEntry(0, "DATA    BIN", kAttrArchive, 2, 512);
  TerminateDir(1);
  uint8_t fd = Open("DATA.BIN");
  EXPECT_LE(fd, 127u) << "Success: FD number must be <=127";
  EXPECT_EQ(fd, 1u)   << "FD 1 should be allocated when FD 0 is busy";
}

TEST_F(FileOpenTest, PopulatesFileSizeFromDirEntry) {
  SetDirEntry(0, "DATA    BIN", kAttrArchive, 2, 600);
  TerminateDir(1);
  Open("DATA.BIN");
  EXPECT_EQ(GetFdSize(0), 600u);
}

TEST_F(FileOpenTest, PopulatesReadPtrAsZero) {
  SetDirEntry(0, "DATA    BIN", kAttrArchive, 2, 600);
  TerminateDir(1);
  Open("DATA.BIN");
  EXPECT_EQ(GetFdReadPtr(0), 0u);
}

TEST_F(FileOpenTest, PopulatesFdStateOpen) {
  SetDirEntry(0, "DATA    BIN", kAttrArchive, 2, 600);
  TerminateDir(1);
  Open("DATA.BIN");
  EXPECT_EQ(GetFdState(0), kFdStateOpen);
}

// ═══════════════════════════════════════════════════════════════════════════════
// file_read
// Contract: reads the next 512-byte sector for the FD in A.
//           Returns bytes-read in X; A is unchanged on success.
//           Error codes: 128=bad FD, 129=FD not open, 130=SD error.
//
// These tests run without a card and only verify the bookkeeping (read pointer
// advancement, byte count returned). See FileReadCardTest for the data.
// ═══════════════════════════════════════════════════════════════════════════════

class FileReadTest : public Fat16Test {
 protected:
  void SetUp() override {
    Fat16Test::SetUp();
    SetBpbDefaults();
  }

  // Configure FD 0 to a ready-to-read state.
  void SetupFd0(uint16_t file_size, uint16_t read_ptr,
                uint16_t start_cluster = 2) {
    uint16_t start_sector =
        static_cast<uint16_t>(35 + (start_cluster - 2));  // data_start=35, spc=1
    SetFdState(0, kFdStateOpen);
    SetFdIoAddr(0, kIoBuffer);
    SetFdStartCluster(0, start_cluster);
    SetFdStartSector(0, start_sector);
    SetFdSize(0, file_size);
    SetFdReadPtr(0, read_ptr);
  }
};

TEST_F(FileReadTest, InvalidFdNumberReturnsError) {
  ASSERT_TRUE(Run(s_file_read_, /*a=fd*/5));
  EXPECT_EQ(A(), 128u);
  EXPECT_EQ(X(), 0u);
}

TEST_F(FileReadTest, ClosedFdReturnsError) {
  SetFdState(0, 0x00);
  ASSERT_TRUE(Run(s_file_read_, /*a=fd*/0));
  EXPECT_EQ(A(), 129u);
  EXPECT_EQ(X(), 0u);
}

TEST_F(FileReadTest, ReadAtEofReturnsZeroBytes) {
  SetupFd0(/*file_size=*/512, /*read_ptr=*/512);
  ASSERT_TRUE(Run(s_file_read_, /*a=fd*/0));
  EXPECT_EQ(X(), 0u);
}

TEST_F(FileReadTest, FirstReadOfTwoSectorFileReturns512Bytes) {
  SetupFd0(/*file_size=*/1024, /*read_ptr=*/0);
  ASSERT_TRUE(Run(s_file_read_, /*a=fd*/0));
  EXPECT_EQ(X(), 512u);
  EXPECT_EQ(GetFdReadPtr(0), 512u);
}

TEST_F(FileReadTest, SecondReadOfTwoSectorFileReturns512Bytes) {
  SetupFd0(/*file_size=*/1024, /*read_ptr=*/512);
  ASSERT_TRUE(Run(s_file_read_, /*a=fd*/0));
  EXPECT_EQ(X(), 512u);
  EXPECT_EQ(GetFdReadPtr(0), 1024u);
}

TEST_F(FileReadTest, PartialLastSectorReturnsCorrectCount) {
  // File is 600 bytes; first 512 already read.
  SetupFd0(/*file_size=*/600, /*read_ptr=*/512);
  ASSERT_TRUE(Run(s_file_read_, /*a=fd*/0));
  // 600 - 512 = 88 bytes in the final sector.
  EXPECT_EQ(X(), 88u);
  EXPECT_EQ(GetFdReadPtr(0), 600u);
}

TEST_F(FileReadTest, ExactlyOneSectorFileReturns512Bytes) {
  SetupFd0(/*file_size=*/512, /*read_ptr=*/0);
  ASSERT_TRUE(Run(s_file_read_, /*a=fd*/0));
  EXPECT_EQ(X(), 512u);
  EXPECT_EQ(GetFdReadPtr(0), 512u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// file_init — BPB parsing
// Pre-populate fat_current_dir_buffer with a synthetic BPB.  The SD stub does
// nothing, so the buffer content remains available for the parser.
// ═══════════════════════════════════════════════════════════════════════════════

class FileInitTest : public Fat16Test {
 protected:
  // Write a minimal valid FAT16 BPB into fat_current_dir_buffer.
  // All multi-byte fields are in little-endian (as on disk).
  void WriteBpb(uint16_t bytes_per_sector, uint8_t num_fats, uint8_t spc,
                uint16_t reserved, uint16_t root_entries, uint16_t spf) {
    uint16_t b = s_dir_buf_;
    std::fill(mem_.begin() + b, mem_.begin() + b + 512, uint8_t{0});
    mem_[b + 0x0b] = bytes_per_sector & 0xFF;
    mem_[b + 0x0c] = bytes_per_sector >> 8;
    mem_[b + 0x0d] = spc;
    mem_[b + 0x0e] = reserved & 0xFF;
    mem_[b + 0x0f] = reserved >> 8;
    mem_[b + 0x10] = num_fats;
    mem_[b + 0x11] = root_entries & 0xFF;
    mem_[b + 0x12] = root_entries >> 8;
    mem_[b + 0x16] = spf & 0xFF;
    mem_[b + 0x17] = spf >> 8;
  }
};

TEST_F(FileInitTest, ParsesSectorsPerCluster) {
  WriteBpb(512, 2, /*spc=*/4, 1, 512, 1);
  ASSERT_TRUE(Run(s_file_init_));
  EXPECT_EQ(M8(s_spc_), 4u);
}

TEST_F(FileInitTest, ComputesSpcMaskForFourSectorsPerCluster) {
  // spc=4 → mask=3 (spc-1).
  WriteBpb(512, 2, /*spc=*/4, 1, 512, 1);
  ASSERT_TRUE(Run(s_file_init_));
  EXPECT_EQ(M8(s_spc_mask_), 3u);
}

TEST_F(FileInitTest, ComputesSpcMaskForOneSectorPerCluster) {
  // spc=1 → mask=0.
  WriteBpb(512, 2, /*spc=*/1, 1, 512, 1);
  ASSERT_TRUE(Run(s_file_init_));
  EXPECT_EQ(M8(s_spc_mask_), 0u);
}

TEST_F(FileInitTest, ComputesSpcMaskForEightSectorsPerCluster) {
  // spc=8 → mask=7.
  WriteBpb(512, 2, /*spc=*/8, 1, 512, 1);
  ASSERT_TRUE(Run(s_file_init_));
  EXPECT_EQ(M8(s_spc_mask_), 7u);
}

TEST_F(FileInitTest, ComputesRootDirStartSector) {
  // root_dir_start = reserved + num_fats * spf = 1 + 2*1 = 3.
  WriteBpb(512, 2, 1, /*reserved=*/1, 512, /*spf=*/1);
  ASSERT_TRUE(Run(s_file_init_));
  EXPECT_EQ(M16(s_root_dir_), 3u);
}

TEST_F(FileInitTest, ComputesDataStartSector) {
  // root_sectors = root_entries / 16 = 512 / 16 = 32.
  // data_start = root_dir_start + root_sectors = 3 + 32 = 35.
  WriteBpb(512, 2, 1, /*reserved=*/1, /*root_entries=*/512, /*spf=*/1);
  ASSERT_TRUE(Run(s_file_init_));
  EXPECT_EQ(M16(s_data_start_), 35u);
}

TEST_F(FileInitTest, ReturnsGracefullyOnWrongBytesPerSector) {
  // 1024 bytes/sector is not supported; should print an error and return.
  WriteBpb(/*bytes_per_sector=*/1024, 2, 1, 1, 512, 1);
  ASSERT_TRUE(Run(s_file_init_)) << "Must not hang on invalid BPB";
}

TEST_F(FileInitTest, ReturnsGracefullyOnWrongFatCount) {
  WriteBpb(512, /*num_fats=*/1, 1, 1, 512, 1);
  ASSERT_TRUE(Run(s_file_init_)) << "Must not hang on invalid FAT count";
}

// ═══════════════════════════════════════════════════════════════════════════════
// fat_load_next_dir_sector
// Contract: increments fat_current_dir_sector_idx, computes the correct sector
// address for either the root directory (cluster==0) or a subdirectory (follows
// FAT chain), issues an SD read, and returns A=0 on success or A>0 when the
// directory is exhausted or an error occurs.
//
// These tests run without a card and only verify the bookkeeping and sector
// address computation. See DirectoryCardTest for the data.
// ═══════════════════════════════════════════════════════════════════════════════

class LoadNextDirSectorTest : public Fat16Test {
 protected:
  void SetUp() override {
    Fat16Test::SetUp();
    SetBpbDefaults(/*data_start=*/35, /*spc=*/1);
    // root_dir_start = 3 (from SetBpbDefaults), data_start = 35
    // → root has 35 - 3 = 32 root sectors (512 entries / 16 per sector).
    W16(s_root_dir_,    3);
    W16(s_data_start_, 35);
    W8(s_cur_dir_sec_idx_, 0);
    W16(s_cur_dir_cluster_, 0);  // root dir
    // Mark FAT sector 0 pre-loaded so fat_cluster_offset won't hit SD.
    W8(s_fat_buf_sector_, 0x00);
  }

  uint16_t BlockAddrLo() const { return M16(s_sd_blk_addr_ + 2); }

  void SetFatEntry(uint8_t cluster, uint16_t next) {
    uint16_t off = static_cast<uint16_t>(s_fat_buf_ + cluster * 2);
    mem_[off]     = next & 0xFF;
    mem_[off + 1] = next >> 8;
  }
};

TEST_F(LoadNextDirSectorTest, RootDir_AdvancesSectorIndex) {
  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_EQ(M8(s_cur_dir_sec_idx_), 1u);
}

TEST_F(LoadNextDirSectorTest, RootDir_ReturnsSuccessForFirstAdvance) {
  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_EQ(A(), 0u);
}

TEST_F(LoadNextDirSectorTest, RootDir_BlockAddressIsRootStartPlusIndex) {
  // sector 1: fat_root_dir_start_sector + 1 = 3 + 1 = 4
  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_EQ(BlockAddrLo(), 4u);
}

TEST_F(LoadNextDirSectorTest, RootDir_SetsIoBufferAddress) {
  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_EQ(M16(s_sd_io_addr_), s_dir_buf_);
}

TEST_F(LoadNextDirSectorTest, RootDir_UpperBlockAddressBytesAreZero) {
  mem_[s_sd_blk_addr_]     = 0xFF;
  mem_[s_sd_blk_addr_ + 1] = 0xFF;
  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_EQ(M8(s_sd_blk_addr_),     0x00u);
  EXPECT_EQ(M8(s_sd_blk_addr_ + 1), 0x00u);
}

TEST_F(LoadNextDirSectorTest, RootDir_ExactlyAtMaxSectorsReturnsError) {
  // root has 32 sectors (3..34). Sector index 32 is one past the end.
  W8(s_cur_dir_sec_idx_, 31);  // will be incremented to 32
  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_GT(A(), 0u);
}

TEST_F(LoadNextDirSectorTest, RootDir_SingleSectorOnly_ExhaustedOnFirstLoad) {
  // root_dir_start=3, data_start=4 → only 1 root sector (sector 3).
  W16(s_root_dir_,   3);
  W16(s_data_start_, 4);
  W8(s_cur_dir_sec_idx_, 0);  // will become 1, which >= max=1
  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_GT(A(), 0u);
}

TEST_F(LoadNextDirSectorTest, RootDir_MultipleSuccessiveLoads) {
  // Three consecutive loads should all succeed for a 32-sector root dir.
  for (int i = 1; i <= 3; ++i) {
    W8(s_cur_dir_sec_idx_, static_cast<uint8_t>(i - 1));
    ASSERT_TRUE(Run(s_load_next_dir_)) << "load " << i;
    EXPECT_EQ(A(), 0u) << "load " << i;
    EXPECT_EQ(BlockAddrLo(), static_cast<uint16_t>(3 + i)) << "load " << i;
  }
}

// Subdirectory tests — fat_current_dir_cluster != 0.
TEST_F(LoadNextDirSectorTest, Subdir_Spc1_LoadsSecondCluster) {
  // Directory starts at cluster 5, FAT: 5 → 6 → EOC.
  // spc=1: sector_idx 0→1 → cluster_index=1 → hop to cluster 6.
  SetFatEntry(5, 6);
  SetFatEntry(6, 0xFFFF);
  W16(s_cur_dir_cluster_, 5);
  W8(s_cur_dir_sec_idx_, 0);

  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_EQ(A(), 0u);
  // fat_cluster_to_sector(6) = data_start + (6-2)*spc = 35 + 4 = 39
  EXPECT_EQ(BlockAddrLo(), 39u);
}

TEST_F(LoadNextDirSectorTest, Subdir_Spc2_LoadsSecondSectorOfSameCluster) {
  // spc=2, spc_mask=1.  sector_idx 0→1: cluster_index = 1/2 = 0 (no hop),
  // sector_in_cluster = 1 & 1 = 1.
  W8(s_spc_,      2);
  W8(s_spc_mask_, 1);
  SetFatEntry(5, 6);
  W16(s_cur_dir_cluster_, 5);
  W8(s_cur_dir_sec_idx_, 0);

  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_EQ(A(), 0u);
  // fat_cluster_to_sector(5) = 35 + (5-2)*2 = 35 + 6 = 41; +1 = 42
  EXPECT_EQ(BlockAddrLo(), 42u);
}

TEST_F(LoadNextDirSectorTest, Subdir_Spc2_LoadsFirstSectorOfSecondCluster) {
  // spc=2, spc_mask=1.  sector_idx 0→2: cluster_index=1, sector_in_cluster=0.
  W8(s_spc_,      2);
  W8(s_spc_mask_, 1);
  SetFatEntry(5, 6);
  SetFatEntry(6, 0xFFFF);
  W16(s_cur_dir_cluster_, 5);
  W8(s_cur_dir_sec_idx_, 1);  // will become 2

  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_EQ(A(), 0u);
  // fat_cluster_to_sector(6) = 35 + (6-2)*2 = 35 + 8 = 43; +0 = 43
  EXPECT_EQ(BlockAddrLo(), 43u);
}

TEST_F(LoadNextDirSectorTest, Subdir_EndOfChain_ReturnsError) {
  // FAT chain 5 → EOC.  sector_idx 0→1 needs to hop once from cluster 5,
  // which gives EOC → no more sectors.
  SetFatEntry(5, 0xFFFF);
  W16(s_cur_dir_cluster_, 5);
  W8(s_cur_dir_sec_idx_, 0);

  ASSERT_TRUE(Run(s_load_next_dir_));
  EXPECT_GT(A(), 0u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// file_cd_cluster — state initialisation
// Verify the new state variables are set by file_cd_cluster.
// ═══════════════════════════════════════════════════════════════════════════════

class FileCdClusterTest : public Fat16Test {
 protected:
  void SetUp() override {
    Fat16Test::SetUp();
    SetBpbDefaults();
  }
};

TEST_F(FileCdClusterTest, RootDir_SavesClusterZero) {
  W16(s_cur_dir_cluster_, 0xBEEF);  // poison
  ASSERT_TRUE(Run(s_file_cd_cluster_, 0, 0, /*x=*/0));
  EXPECT_EQ(M16(s_cur_dir_cluster_), 0u);
}

TEST_F(FileCdClusterTest, Subdir_SavesClusterNumber) {
  W16(s_cur_dir_cluster_, 0xBEEF);  // poison
  ASSERT_TRUE(Run(s_file_cd_cluster_, 0, 0, /*x=*/7));
  EXPECT_EQ(M16(s_cur_dir_cluster_), 7u);
}

TEST_F(FileCdClusterTest, ResetsSectorIndexToZero) {
  W8(s_cur_dir_sec_idx_, 0xFF);  // poison
  ASSERT_TRUE(Run(s_file_cd_cluster_, 0, 0, /*x=*/0));
  EXPECT_EQ(M8(s_cur_dir_sec_idx_), 0u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// Tests on a formatted card
// ═══════════════════════════════════════════════════════════════════════════════

class CardTest : public Fat16Test {
 protected:
  static constexpr uint8_t kReadError = 130;

  // Inserts an empty card. Call Init() after setting up its contents.
  FakeCard& InsertCard(int sectors_per_cluster = 1, int root_sectors = 4) {
    card_ = std::make_unique<FakeCard>(sectors_per_cluster, root_sectors);
    return *card_;
  }

  void Init() {
    ASSERT_TRUE(Run(s_file_init_));
    ASSERT_EQ(output_, "");
  }

  // Returns what file_ls prints.
  std::string Ls() {
    output_.clear();
    EXPECT_TRUE(Run(s_file_ls_)) << "file_ls hangs";
    return output_;
  }

  // Returns what file_cd prints. That's nothing on success.
  std::string Cd(const char* name) {
    output_.clear();
    EXPECT_TRUE(Run(s_file_cd_, 0, 0, Str(name))) << "file_cd hangs";
    return output_;
  }

  // Returns the file descriptor, or an error number above 127.
  uint8_t Open(const char* name) {
    EXPECT_TRUE(Run(s_file_open_, kIoBuffer >> 8, kIoBuffer & 0xFF, Str(name)))
        << "file_open hangs";
    return A();
  }

  // Opens and closes the file. Returns its first cluster, 0 if it's not found.
  int FirstCluster(const char* name) {
    const uint8_t fd = Open(name);
    if (fd > 127) return 0;
    const uint16_t cluster = M16(FdBase(fd) + kFdStartClusterOffset);
    EXPECT_TRUE(Run(s_file_close_, fd));
    return cluster;
  }

  // Reads the open file until the end.
  std::string ReadAll(uint8_t fd) {
    std::string data;
    while (true) {
      EXPECT_TRUE(Run(s_file_read_, fd)) << "file_read hangs";
      EXPECT_EQ(A(), fd);
      if (A() != fd || X() == 0) return data;
      EXPECT_LE(X(), 512u);
      data.append(mem_.begin() + kIoBuffer, mem_.begin() + kIoBuffer + X());
    }
  }

  // "FILE007 TXT" for 7
  static std::string DiskName(int i) { return Name(i, " "); }
  // "FILE007.TXT" for 7
  static std::string FileName(int i) { return Name(i, "."); }

  // What file_ls prints for DiskName(first) to DiskName(last).
  static std::string Listing(int first, int last) {
    std::string result;
    for (int i = first; i <= last; ++i) {
      result += Name(i, "  ") + "\n";  // "FILE007  TXT"
    }
    return result;
  }

  // What file_ls prints for a directory.
  static std::string DirectoryLine(std::string name) {
    name.resize(12, ' ');  // Name, space, extension
    return name + " <DIR>\n";
  }

 private:
  static std::string Name(int i, const char* separator) {
    std::string number = std::to_string(i);
    number.insert(0, 3 - number.size(), '0');
    return "FILE" + number + separator + "TXT";
  }
};

// ── Directories ──────────────────────────────────────────────────────────────

class DirectoryCardTest : public CardTest {
 protected:
  static constexpr char kNoDirectory[] = "Could not find directory";
  static constexpr char kCardError[] = "Failed to read from SD card\n";

  // File i has 100 + i as its first cluster.
  void FillRoot(int count) {
    for (int i = 0; i < count; ++i) {
      card_->SetRootEntry(i, DiskName(i), kAttrArchive, 100 + i, 1);
    }
  }
  void FillDir(const std::vector<uint16_t>& clusters, int count) {
    card_->Allocate(clusters);
    for (int i = 0; i < count; ++i) {
      card_->SetDirEntry(clusters, i, DiskName(i), kAttrArchive, 100 + i, 1);
    }
  }
};

TEST_F(DirectoryCardTest, EmptyRoot) {
  InsertCard();
  Init();
  EXPECT_EQ(Ls(), "");
  EXPECT_EQ(Open("TEST.TXT"), 128u);
}

TEST_F(DirectoryCardTest, ListsFilesAndDirectories) {
  FakeCard& card = InsertCard();
  card.SetRootEntry(0, "TEST    TXT", kAttrArchive, 2, 1);
  card.SetRootEntry(1, "\xe5" "ELETED TXT", kAttrArchive, 3, 1);
  card.SetRootEntry(2, "GAMES      ", kAttrSubdir, 4);
  Init();
  EXPECT_EQ(Ls(), "TEST     TXT\n" + DirectoryLine("GAMES"));
}

TEST_F(DirectoryCardTest, ListsRootWithSeveralSectors) {
  InsertCard();
  FillRoot(40);
  Init();
  EXPECT_EQ(Ls(), Listing(0, 39));
}

TEST_F(DirectoryCardTest, ListsTheSameTwice) {
  InsertCard();
  FillRoot(40);
  Init();
  Ls();
  EXPECT_EQ(Ls(), Listing(0, 39));
}

TEST_F(DirectoryCardTest, ListsFullRoot) {
  // There is no end marker, the listing has to stop before the data region.
  InsertCard(/*sectors_per_cluster=*/1, /*root_sectors=*/2);
  FillRoot(32);
  Init();
  EXPECT_EQ(Ls(), Listing(0, 31));
  EXPECT_EQ(Ls(), Listing(0, 31));
}

TEST_F(DirectoryCardTest, FindsFilesInAnyOrder) {
  InsertCard();
  FillRoot(40);
  Init();
  for (int i : {0, 39, 0, 20, 15, 16, 31, 32, 1}) {
    EXPECT_EQ(FirstCluster(FileName(i).c_str()), 100 + i);
  }
}

TEST_F(DirectoryCardTest, FindsFilesAfterAFailedSearch) {
  InsertCard();
  FillRoot(40);
  Init();
  EXPECT_EQ(FirstCluster("MISSING.TXT"), 0);
  EXPECT_EQ(FirstCluster("FILE000.TXT"), 100);
  EXPECT_EQ(Ls(), Listing(0, 39));
}

TEST_F(DirectoryCardTest, SearchStopsAtTheEndOfAFullRoot) {
  InsertCard(/*sectors_per_cluster=*/1, /*root_sectors=*/2);
  FillRoot(32);
  Init();
  EXPECT_EQ(FirstCluster("MISSING.TXT"), 0);
  EXPECT_EQ(FirstCluster("FILE031.TXT"), 131);
}

TEST_F(DirectoryCardTest, SmallDirectoriesAreOnlyReadOnce) {
  InsertCard();
  FillRoot(3);
  Init();
  sectors_read_.clear();
  EXPECT_EQ(Ls(), Listing(0, 2));
  EXPECT_EQ(FirstCluster("FILE002.TXT"), 102);
  EXPECT_TRUE(sectors_read_.empty());
}

TEST_F(DirectoryCardTest, SubdirectoryWithSeveralClusters) {
  FakeCard& card = InsertCard();
  card.SetRootEntry(0, "BIG        ", kAttrSubdir, 5);
  FillDir({5, 9, 7}, 40);  // Deliberately out of order
  Init();
  EXPECT_EQ(Cd("BIG"), "");
  EXPECT_EQ(Ls(), Listing(0, 39));
  EXPECT_EQ(FirstCluster("FILE039.TXT"), 139);
  EXPECT_EQ(FirstCluster("FILE000.TXT"), 100);
}

TEST_F(DirectoryCardTest, SubdirectoryWithSeveralSectorsPerCluster) {
  FakeCard& card = InsertCard(/*sectors_per_cluster=*/4);
  card.SetRootEntry(0, "BIG        ", kAttrSubdir, 5);
  FillDir({5, 3}, 100);
  Init();
  EXPECT_EQ(Cd("BIG"), "");
  EXPECT_EQ(Ls(), Listing(0, 99));
  EXPECT_EQ(FirstCluster("FILE099.TXT"), 199);
  EXPECT_EQ(FirstCluster("FILE000.TXT"), 100);
}

TEST_F(DirectoryCardTest, FullSubdirectoryEndsWithTheClusterChain) {
  FakeCard& card = InsertCard();
  card.SetRootEntry(0, "FULL       ", kAttrSubdir, 5);
  FillDir({5, 6}, 32);
  Init();
  EXPECT_EQ(Cd("FULL"), "");
  EXPECT_EQ(Ls(), Listing(0, 31));
  EXPECT_EQ(FirstCluster("MISSING.TXT"), 0);
  EXPECT_EQ(Ls(), Listing(0, 31));
}

TEST_F(DirectoryCardTest, CdToTheEndOfALargeDirectoryAndBack) {
  FakeCard& card = InsertCard();
  FillRoot(35);
  card.SetRootEntry(35, "SUB        ", kAttrSubdir, 5);
  card.Allocate({5});
  card.SetDirEntry({5}, 0, ".          ", kAttrSubdir, 5);
  card.SetDirEntry({5}, 1, "..         ", kAttrSubdir, 0);  // 0 is the root
  Init();
  EXPECT_EQ(Cd("SUB"), "");
  EXPECT_EQ(Ls(), DirectoryLine(".") + DirectoryLine(".."));
  EXPECT_EQ(Cd(".."), "");
  EXPECT_EQ(FirstCluster("FILE000.TXT"), 100);
  EXPECT_EQ(Ls(), Listing(0, 34) + DirectoryLine("SUB"));
}

TEST_F(DirectoryCardTest, FailedCdStaysInTheDirectory) {
  InsertCard();
  FillRoot(40);
  Init();
  EXPECT_EQ(Cd("MISSING"), kNoDirectory);
  EXPECT_EQ(Ls(), Listing(0, 39));
}

TEST_F(DirectoryCardTest, ReadErrorInALaterSector) {
  FakeCard& card = InsertCard();
  FillRoot(40);
  Init();
  card.Break(FakeCard::kRootSector + 1);
  EXPECT_EQ(Ls(), Listing(0, 15) + kCardError);
  EXPECT_EQ(Open("FILE020.TXT"), 128u);
  EXPECT_EQ(FirstCluster("FILE000.TXT"), 100);
  card.Repair(FakeCard::kRootSector + 1);
  EXPECT_EQ(Ls(), Listing(0, 39));
}

TEST_F(DirectoryCardTest, ReadErrorWhenGoingBackToTheFirstSector) {
  FakeCard& card = InsertCard();
  FillRoot(40);
  Init();
  EXPECT_EQ(FirstCluster("FILE039.TXT"), 139);
  card.Break(FakeCard::kRootSector);
  EXPECT_EQ(Ls(), kCardError);
  EXPECT_EQ(Open("FILE039.TXT"), 128u);
  card.Repair(FakeCard::kRootSector);
  EXPECT_EQ(Ls(), Listing(0, 39));
}

TEST_F(DirectoryCardTest, LoopInTheClusterChainDoesNotHang) {
  FakeCard& card = InsertCard();
  card.SetRootEntry(0, "LOOP       ", kAttrSubdir, 5);
  FillDir({5, 6}, 32);
  card.SetFat(6, 5);
  Init();
  EXPECT_EQ(Cd("LOOP"), "");
  EXPECT_EQ(FirstCluster("MISSING.TXT"), 0);
  EXPECT_EQ(FirstCluster("FILE000.TXT"), 100);
}

// ── Reading files ────────────────────────────────────────────────────────────

class FileReadCardTest : public CardTest {
 protected:
  // Creates TEST.TXT in the given clusters.
  std::string MakeFile(const std::vector<uint16_t>& clusters, int size) {
    std::string data;
    for (int i = 0; i < size; ++i) {
      // Different in each sector
      data += static_cast<char>('A' + (i + i / 512) % 26);
    }
    card_->Allocate(clusters);
    card_->SetFileData(clusters, data);
    card_->SetRootEntry(0, "TEST    TXT", kAttrArchive, clusters[0],
                        static_cast<uint16_t>(size));
    return data;
  }

  // Reads from file descriptor 0 and expects an error.
  void ExpectReadError(uint8_t error) {
    const uint16_t position = GetFdReadPtr(0);
    ASSERT_TRUE(Run(s_file_read_, 0));
    EXPECT_EQ(A(), error);
    EXPECT_EQ(X(), 0u);
    EXPECT_EQ(GetFdReadPtr(0), position) << "Read pointer moved";
  }
};

TEST_F(FileReadCardTest, ReadsFilesOfDifferentSizes) {
  for (int size : {1, 511, 512, 513, 1024, 1300, 2048}) {
    SCOPED_TRACE(size);
    InsertCard();
    const std::string data = MakeFile({5, 9, 7, 30}, size);
    Init();
    ASSERT_EQ(Open("TEST.TXT"), 0u);
    EXPECT_EQ(ReadAll(0), data);
  }
}

TEST_F(FileReadCardTest, ReadsSeveralSectorsPerCluster) {
  InsertCard(/*sectors_per_cluster=*/4);
  const std::string data = MakeFile({8, 3, 5}, 10 * 512 + 7);
  Init();
  ASSERT_EQ(Open("TEST.TXT"), 0u);
  EXPECT_EQ(ReadAll(0), data);
}

TEST_F(FileReadCardTest, LastClusterCanBeAbove255) {
  // Only the FAT entries of the clusters before it are needed.
  InsertCard();
  const std::string data = MakeFile({5, 300}, 1024);
  Init();
  ASSERT_EQ(Open("TEST.TXT"), 0u);
  EXPECT_EQ(ReadAll(0), data);
}

TEST_F(FileReadCardTest, ClusterChainThroughUnsupportedCluster) {
  InsertCard();
  MakeFile({5, 300, 6}, 3 * 512);
  Init();
  ASSERT_EQ(Open("TEST.TXT"), 0u);
  ASSERT_TRUE(Run(s_file_read_, 0));
  ASSERT_TRUE(Run(s_file_read_, 0));
  EXPECT_EQ(X(), 512u);
  ExpectReadError(132);
}

TEST_F(FileReadCardTest, ClusterChainShorterThanTheFile) {
  FakeCard& card = InsertCard();
  MakeFile({5, 6}, 1024);
  card.SetFat(5, FakeCard::kEndOfChain);
  Init();
  ASSERT_EQ(Open("TEST.TXT"), 0u);
  ASSERT_TRUE(Run(s_file_read_, 0));
  EXPECT_EQ(X(), 512u);
  ExpectReadError(135);
}

TEST_F(FileReadCardTest, FatReadError) {
  FakeCard& card = InsertCard();
  const std::string data = MakeFile({5, 6}, 1024);
  Init();
  ASSERT_EQ(Open("TEST.TXT"), 0u);
  ASSERT_TRUE(Run(s_file_read_, 0));
  card.Break(FakeCard::kFatSector);
  ExpectReadError(133);
  // The read pointer didn't move, so this can continue.
  card.Repair(FakeCard::kFatSector);
  EXPECT_EQ(ReadAll(0), data.substr(512));
}

TEST_F(FileReadCardTest, DataReadError) {
  FakeCard& card = InsertCard();
  const std::string data = MakeFile({5, 6}, 1024);
  Init();
  ASSERT_EQ(Open("TEST.TXT"), 0u);
  card.Break(card.ClusterSector(5));
  ExpectReadError(kReadError);
  card.Repair(card.ClusterSector(5));
  EXPECT_EQ(ReadAll(0), data);
}

}  // namespace
}  // namespace eight_bit
