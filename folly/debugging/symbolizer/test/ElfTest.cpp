/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <array>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <folly/debugging/symbolizer/Elf.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <algorithm>
#include <filesystem>
#include <iterator>
#include <string>
#include <vector>

#include <gmock/gmock.h>
#include <folly/Conv.h>
#include <folly/CppAttributes.h>
#include <folly/File.h>
#include <folly/FileUtil.h>
#include <folly/String.h>
#include <folly/Subprocess.h>
#include <folly/Utility.h>
#include <folly/debugging/symbolizer/detail/Debug.h>
#include <folly/portability/GTest.h>
#include <folly/testing/TestUtil.h>

#if FOLLY_HAVE_ELF

using folly::symbolizer::ElfEhdr;
using folly::symbolizer::ElfFile;
using folly::symbolizer::ElfNhdr;
using folly::symbolizer::ElfPhdr;
using folly::symbolizer::ElfShdr;
using folly::symbolizer::ElfSym;

// Add some symbols for testing. Note that we have to be careful with type
// signatures here to prevent name mangling
extern "C" {
[[gnu::used, FOLLY_ATTR_GNU_RETAIN]] uint64_t kIntegerValue = 1234567890ULL;
[[gnu::used, FOLLY_ATTR_GNU_RETAIN]] const char* kStringValue = "coconuts";
[[gnu::noinline, gnu::used, FOLLY_ATTR_GNU_RETAIN]] int sum_func(
    int lhs, int rhs) {
  return lhs + rhs;
}
[[gnu::noinline, gnu::used, FOLLY_ATTR_GNU_RETAIN]] int sub_func(
    int lhs, int rhs) {
  return lhs - rhs;
}
}

const char* const kDefaultElf = "/proc/self/exe";
class ElfTest : public ::testing::Test {
 protected:
  ElfFile elfFile_{kDefaultElf};
};

std::vector<uint8_t> relocatableElf(size_t sectionCount = 1) {
  ElfFile source(kDefaultElf);
  auto header = source.elfHeader();
  header.e_type = ET_REL;
  header.e_phoff = 0;
  header.e_phnum = 0;
  header.e_phentsize = 0;
  header.e_shoff = sizeof(ElfEhdr);
  header.e_shentsize = sizeof(ElfShdr);
  header.e_shnum = static_cast<decltype(header.e_shnum)>(sectionCount);
  header.e_shstrndx = SHN_UNDEF;

  std::vector<uint8_t> bytes(sizeof(header) + sectionCount * sizeof(ElfShdr));
  std::memcpy(bytes.data(), &header, sizeof(header));
  return bytes;
}

void overwriteHeader(std::vector<uint8_t>& bytes, const ElfEhdr& header) {
  ASSERT_GE(bytes.size(), sizeof(header));
  std::memcpy(bytes.data(), &header, sizeof(header));
}

ElfEhdr readHeader(const std::vector<uint8_t>& bytes) {
  EXPECT_GE(bytes.size(), sizeof(ElfEhdr));
  ElfEhdr header{};
  std::memcpy(&header, bytes.data(), sizeof(header));
  return header;
}

// Relocatable ELF whose .gnu_debuglink section names @debugName.
std::vector<uint8_t> debugLinkElf(std::string_view debugName) {
  constexpr size_t kShstrtab = 1;
  constexpr size_t kDebugLink = 2;
  constexpr size_t kSectionCount = 3;
  constexpr std::string_view kNames{"\0.shstrtab\0.gnu_debuglink\0", 26};
  auto bytes = relocatableElf(kSectionCount);
  auto header = readHeader(bytes);
  header.e_shstrndx = kShstrtab;
  overwriteHeader(bytes, header);

  ElfShdr shdrs[kSectionCount]{};
  shdrs[kShstrtab].sh_type = SHT_STRTAB;
  shdrs[kShstrtab].sh_name = folly::to_narrow(kNames.find(".shstrtab"));
  shdrs[kShstrtab].sh_offset = bytes.size();
  shdrs[kShstrtab].sh_size = kNames.size();
  bytes.insert(bytes.end(), kNames.begin(), kNames.end());

  // The name, NUL-padded to a multiple of 4 bytes, then a 4-byte CRC.
  std::string link(debugName);
  link.resize(((debugName.size() + 4) & ~size_t{3}) + 4, '\0');
  shdrs[kDebugLink].sh_type = SHT_PROGBITS;
  shdrs[kDebugLink].sh_name = folly::to_narrow(kNames.find(".gnu_debuglink"));
  shdrs[kDebugLink].sh_offset = bytes.size();
  shdrs[kDebugLink].sh_size = link.size();
  bytes.insert(bytes.end(), link.begin(), link.end());

  std::memcpy(bytes.data() + sizeof(ElfEhdr), shdrs, sizeof(shdrs));
  return bytes;
}

TEST_F(ElfTest, IntegerValue) {
  auto sym = elfFile_.getSymbolByName("kIntegerValue");
  EXPECT_NE(nullptr, sym.first) << "Failed to look up symbol kIntegerValue";
  EXPECT_EQ(kIntegerValue, *elfFile_.getSymbolValue<uint64_t>(sym.second));
}

TEST_F(ElfTest, UnalignedAddressValue) {
  auto sym = elfFile_.getSymbolByName("kIntegerValue");
  ASSERT_NE(nullptr, sym.first) << "Failed to look up symbol kIntegerValue";
  const auto* value =
      elfFile_.getAddressValue<uint32_t>(sym.second->st_value + 1);
  ASSERT_NE(nullptr, value);
  uint32_t expected;
  std::memcpy(
      &expected,
      reinterpret_cast<const char*>(&kIntegerValue) + 1,
      sizeof(expected));
  uint32_t actual;
  std::memcpy(&actual, value, sizeof(actual));
  EXPECT_EQ(expected, actual);
}

TEST_F(ElfTest, PointerValue) {
  auto sym = elfFile_.getSymbolByName("kStringValue");
  EXPECT_NE(nullptr, sym.first) << "Failed to look up symbol kStringValue";
  ElfW(Addr) addr = *elfFile_.getSymbolValue<ElfW(Addr)>(sym.first, sym.second);
  // Let's check the address for the symbol against our own copy of
  // kStringValue.
  // For PIE binaries we need to adjust the address due to relocation.
  auto binaryOffset = folly::symbolizer::detail::get_r_debug()->r_map->l_addr;
  EXPECT_EQ(
      static_cast<const void*>(&kStringValue),
      reinterpret_cast<const void*>(binaryOffset + sym.second->st_value));
  if (binaryOffset == 0) { // non-PIE
    // Only do this check if we have a non-PIE. For the PIE case, the compiler
    // could put a 0 in the .data section for kStringValue, and then rely on
    // the dynamic linker to fill in the actual pointer to the .rodata section
    // via relocation; the actual offset of the string is encoded in the
    // .rela.dyn section, which isn't parsed in the current implementation of
    // ElfFile.
    const char* str = elfFile_.getAddressValue<const char>(addr);
    EXPECT_STREQ(kStringValue, str);
  }
}

TEST_F(ElfTest, SymbolByName) {
  auto sym = elfFile_.getSymbolByName("sum_func");
  EXPECT_NE(nullptr, sym.first) << "Failed to look up symbol sum_func";

  sym = elfFile_.getSymbolByName("sum_func", {STT_OBJECT});
  EXPECT_EQ(nullptr, sym.first) << "Unexpectedly look up of non-object symbol.";

  sym = elfFile_.getSymbolByName("sum_func", {STT_FUNC});
  EXPECT_NE(nullptr, sym.first)
      << "Failed to look up symbol sum_func when specifying type";

  sym = elfFile_.getSymbolByName("kIntegerValue", {STT_FUNC});
  EXPECT_EQ(nullptr, sym.first) << "Unexpected look up of non-func symbol.";

  sym = elfFile_.getSymbolByName("kIntegerValue", {STT_OBJECT});
  EXPECT_NE(nullptr, sym.first)
      << "Failed to look up symbol kIntegerValue when specifying type";
}

TEST_F(ElfTest, NullNamesReturnNoResults) {
  EXPECT_EQ(nullptr, elfFile_.getSectionByName(nullptr));
  const auto symbol = elfFile_.getSymbolByName(nullptr);
  EXPECT_EQ(nullptr, symbol.first);
  EXPECT_EQ(nullptr, symbol.second);
}

TEST_F(ElfTest, NullSymbolValueReturnsNull) {
  EXPECT_EQ(nullptr, elfFile_.getSymbolValue<uint64_t>(nullptr));
}

struct XindexElfOptions {
  // Section type for the index table; resolution needs SHT_SYMTAB_SHNDX.
  uint32_t symndxType = SHT_SYMTAB_SHNDX;
  // Entry size for the index table; resolution needs sizeof(uint32_t).
  uint64_t symndxEntsize = sizeof(uint32_t);
  // Bytes in the index table; both entries must fit to resolve.
  size_t symndxSize = 2 * sizeof(uint32_t);
  // Real section index recorded for the test symbol.
  uint32_t symndxEntry = 3;
  // Section count to record in section 0 instead of e_shnum.
  std::optional<uint64_t> extendedSectionCount = std::nullopt;
};

// Minimal relocatable-style ELF whose single object symbol uses an extended
// section index. No large section count is needed: the SHN_XINDEX path keys
// off st_shndx alone.
std::vector<uint8_t> xindexElf(const XindexElfOptions& options = {}) {
  ElfFile source(kDefaultElf);
  auto header = source.elfHeader();
  constexpr size_t kSymtab = 1;
  constexpr size_t kSymndx = 2;
  constexpr size_t kData = 3;
  constexpr size_t kStrtab = 4;
  constexpr size_t kSectionCount = 5;
  header.e_phoff = sizeof(ElfEhdr);
  header.e_phnum = 1;
  header.e_phentsize = sizeof(ElfPhdr);
  header.e_shoff = sizeof(ElfEhdr) + sizeof(ElfPhdr);
  header.e_shentsize = sizeof(ElfShdr);
  header.e_shnum = options.extendedSectionCount ? 0 : kSectionCount;
  header.e_shstrndx = SHN_UNDEF;

  std::vector<uint8_t> bytes;
  auto appendBytes = [&](const void* data, size_t size) {
    const size_t offset = bytes.size();
    bytes.resize(offset + size);
    std::memcpy(bytes.data() + offset, data, size);
  };

  bytes.resize(
      sizeof(ElfEhdr) + sizeof(ElfPhdr) + kSectionCount * sizeof(ElfShdr));

  ElfSym syms[2]{};
  syms[1].st_name = 1;
  syms[1].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_OBJECT);
  syms[1].st_shndx = SHN_XINDEX;
  syms[1].st_value = 0x4004;
  syms[1].st_size = sizeof(uint64_t);
  const size_t symtabOffset = bytes.size();
  appendBytes(syms, sizeof(syms));

  const size_t symndxOffset = bytes.size();
  const uint32_t indices[2] = {0, options.symndxEntry};
  appendBytes(indices, std::min(options.symndxSize, sizeof(indices)));
  bytes.resize(symndxOffset + options.symndxSize);

  const size_t dataOffset = bytes.size();
  uint8_t data[16]{};
  const uint64_t expected = 0x1122334455667788ULL;
  std::memcpy(data + 4, &expected, sizeof(expected));
  appendBytes(data, sizeof(data));

  const char strings[] = "\0xindex";
  const size_t strtabOffset = bytes.size();
  appendBytes(strings, sizeof(strings));

  ElfShdr shdrs[kSectionCount]{};
  shdrs[0].sh_size = options.extendedSectionCount.value_or(0);
  shdrs[kSymtab].sh_type = SHT_SYMTAB;
  shdrs[kSymtab].sh_offset = symtabOffset;
  shdrs[kSymtab].sh_size = sizeof(syms);
  shdrs[kSymtab].sh_link = kStrtab;
  shdrs[kSymtab].sh_info = 1;
  shdrs[kSymtab].sh_entsize = sizeof(ElfSym);
  shdrs[kSymtab].sh_addralign = alignof(ElfSym);
  shdrs[kSymndx].sh_type = options.symndxType;
  shdrs[kSymndx].sh_offset = symndxOffset;
  shdrs[kSymndx].sh_size = options.symndxSize;
  shdrs[kSymndx].sh_link = kSymtab;
  shdrs[kSymndx].sh_entsize = options.symndxEntsize;
  shdrs[kSymndx].sh_addralign = alignof(uint32_t);
  shdrs[kData].sh_type = SHT_PROGBITS;
  shdrs[kData].sh_offset = dataOffset;
  shdrs[kData].sh_size = sizeof(data);
  shdrs[kData].sh_addr = 0x4000;
  shdrs[kData].sh_addralign = alignof(uint64_t);
  shdrs[kStrtab].sh_type = SHT_STRTAB;
  shdrs[kStrtab].sh_offset = strtabOffset;
  shdrs[kStrtab].sh_size = sizeof(strings);
  std::memcpy(bytes.data() + sizeof(ElfEhdr), shdrs, sizeof(shdrs));
  ElfPhdr phdr{};
  phdr.p_type = PT_LOAD;
  phdr.p_flags = PF_R;
  phdr.p_offset = 0;
  phdr.p_filesz = bytes.size();
  phdr.p_memsz = bytes.size();
  phdr.p_align = 0x1000;
  std::memcpy(bytes.data() + sizeof(ElfEhdr), &phdr, sizeof(phdr));
  std::memcpy(
      bytes.data() + sizeof(ElfEhdr) + sizeof(ElfPhdr), shdrs, sizeof(shdrs));
  std::memcpy(bytes.data(), &header, sizeof(header));
  return bytes;
}

TEST_F(ElfTest, ExtendedSectionIndexResolvesThroughSymndx) {
  folly::test::TemporaryFile tmpFile;
  const auto bytes = xindexElf();
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  auto sym = elfFile.getSymbolByName("xindex", {STT_OBJECT});
  ASSERT_NE(nullptr, sym.first);
  ASSERT_NE(nullptr, sym.second);
  EXPECT_EQ(SHN_XINDEX, sym.second->st_shndx);
  // The value sits at a 4-byte boundary, so read it as bytes.
  using ValueBytes = std::array<uint8_t, sizeof(uint64_t)>;
  const auto* value = elfFile.getSymbolValue<ValueBytes>(sym.first, sym.second);
  ASSERT_NE(nullptr, value);
  uint64_t actual;
  std::memcpy(&actual, value->data(), sizeof(actual));
  EXPECT_EQ(0x1122334455667788ULL, actual);
  // Without the table hint the extended index still misses.
  EXPECT_EQ(nullptr, elfFile.getSymbolValue<ValueBytes>(sym.second));
}

TEST_F(ElfTest, ExtendedSectionIndexRejectsMismatchedSymndx) {
  folly::test::TemporaryFile tmpFile;
  const auto bytes = xindexElf({.symndxType = SHT_PROGBITS});
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  auto sym = elfFile.getSymbolByName("xindex", {STT_OBJECT});
  ASSERT_NE(nullptr, sym.first);
  ASSERT_NE(nullptr, sym.second);
  EXPECT_EQ(nullptr, elfFile.getSymbolValue<uint64_t>(sym.first, sym.second));
}

TEST_F(ElfTest, ExtendedSectionIndexRejectsTruncatedSymndx) {
  folly::test::TemporaryFile tmpFile;
  const auto bytes = xindexElf({.symndxSize = sizeof(uint32_t)});
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  auto sym = elfFile.getSymbolByName("xindex", {STT_OBJECT});
  ASSERT_NE(nullptr, sym.first);
  ASSERT_NE(nullptr, sym.second);
  EXPECT_EQ(nullptr, elfFile.getSymbolValue<uint64_t>(sym.first, sym.second));
}

TEST_F(ElfTest, ExtendedSectionIndexRejectsOutOfRangeIndex) {
  folly::test::TemporaryFile tmpFile;
  const auto bytes = xindexElf({.symndxEntry = 99});
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  auto sym = elfFile.getSymbolByName("xindex", {STT_OBJECT});
  ASSERT_NE(nullptr, sym.first);
  ASSERT_NE(nullptr, sym.second);
  EXPECT_EQ(nullptr, elfFile.getSymbolValue<uint64_t>(sym.first, sym.second));
}

TEST_F(ElfTest, ExtendedSectionIndexRejectsBadSymndxEntsize) {
  folly::test::TemporaryFile tmpFile;
  const auto bytes = xindexElf({.symndxEntsize = sizeof(uint64_t)});
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  auto sym = elfFile.getSymbolByName("xindex", {STT_OBJECT});
  ASSERT_NE(nullptr, sym.first);
  ASSERT_NE(nullptr, sym.second);
  EXPECT_EQ(nullptr, elfFile.getSymbolValue<uint64_t>(sym.first, sym.second));
}

TEST_F(ElfTest, SymbolValueRejectsUndefAndReservedSectionIndices) {
  // Build an executable ELF with > 65536 sections so SHN_ABS (0xfff1),
  // SHN_COMMON (0xfff2), and literal SHN_XINDEX (0xffff) all index real
  // sections if not screened as reserved, and a true >16-bit extended section
  // index (0x10004) catches 16-bit truncation of SHT_SYMTAB_SHNDX entries.
  // Section 0 uses SHT_PROGBITS (malformed per gABI, accepted by openNoThrow)
  // so SHN_UNDEF guards are tested independently of valueAt's SHT_NULL guard,
  // while kNullSection isolates valueAt's SHT_NULL guard directly.
  constexpr size_t kSymtab = 1;
  constexpr size_t kWrongSymndx = 2;
  constexpr size_t kSymndx = 3;
  constexpr size_t kStrtab = 4;
  constexpr size_t kNullSection = 5;
  constexpr size_t kExtendedSection = 0x10000 + kStrtab;
  constexpr size_t kSectionCount = kExtendedSection + 1;

  ElfFile source(kDefaultElf);
  auto header = source.elfHeader();
  header.e_type = ET_EXEC;
  header.e_phoff = sizeof(ElfEhdr);
  header.e_phnum = 1;
  header.e_phentsize = sizeof(ElfPhdr);
  header.e_shoff = sizeof(ElfEhdr) + sizeof(ElfPhdr);
  header.e_shentsize = sizeof(ElfShdr);
  header.e_shnum = 0; // extended section count in section 0
  header.e_shstrndx = SHN_UNDEF;

  const size_t tableEnd =
      sizeof(ElfEhdr) + sizeof(ElfPhdr) + kSectionCount * sizeof(ElfShdr);
  std::vector<uint8_t> bytes(tableEnd, 0);
  auto appendBytes = [&](const void* data, size_t size) {
    const size_t offset = bytes.size();
    bytes.resize(offset + size);
    std::memcpy(bytes.data() + offset, data, size);
    return offset;
  };

  constexpr uint64_t kDataAddr = 0x4000;
  constexpr uint64_t kExtendedAddr = 0x5000;
  const uint64_t payload = 0xdeadbeefcafebabeULL;
  const uint64_t extendedPayload = 0x0123456789abcdefULL;
  const size_t dataOffset = appendBytes(&payload, sizeof(payload));
  const size_t extendedDataOffset =
      appendBytes(&extendedPayload, sizeof(extendedPayload));

  ElfSym syms[7]{};
  // 1: SHN_UNDEF
  syms[1].st_name = 1;
  syms[1].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_OBJECT);
  syms[1].st_shndx = SHN_UNDEF;
  syms[1].st_value = 0;
  syms[1].st_size = sizeof(uint32_t);
  // 2: SHN_ABS
  syms[2].st_name = 7;
  syms[2].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_OBJECT);
  syms[2].st_shndx = SHN_ABS;
  syms[2].st_value = kDataAddr;
  syms[2].st_size = sizeof(uint64_t);
  // 3: SHN_COMMON
  syms[3].st_name = 11;
  syms[3].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_OBJECT);
  syms[3].st_shndx = SHN_COMMON;
  syms[3].st_value = kDataAddr;
  syms[3].st_size = sizeof(uint64_t);
  // 4: SHN_XINDEX pointing to SHN_UNDEF (0) in SHT_SYMTAB_SHNDX
  syms[4].st_name = 18;
  syms[4].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_OBJECT);
  syms[4].st_shndx = SHN_XINDEX;
  syms[4].st_value = 0;
  syms[4].st_size = sizeof(uint32_t);
  // 5: non-zero st_shndx pointing to a non-zero SHT_NULL section (tests
  // valueAt's independent SHT_NULL guard)
  syms[5].st_name = 25;
  syms[5].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_OBJECT);
  syms[5].st_shndx = kNullSection;
  syms[5].st_value = kDataAddr;
  syms[5].st_size = sizeof(uint64_t);
  // 6: SHN_XINDEX pointing to a real section at index > UINT16_MAX
  syms[6].st_name = 33;
  syms[6].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_OBJECT);
  syms[6].st_shndx = SHN_XINDEX;
  syms[6].st_value = kExtendedAddr;
  syms[6].st_size = sizeof(uint64_t);
  const size_t symtabOffset = appendBytes(syms, sizeof(syms));

  const uint32_t wrongSymndxEntries[7] = {0, 0, 0, 0, SHN_ABS, 0, SHN_UNDEF};
  const size_t wrongSymndxOffset =
      appendBytes(wrongSymndxEntries, sizeof(wrongSymndxEntries));

  const uint32_t symndxEntries[7] = {
      0, 0, 0, 0, SHN_UNDEF, 0, static_cast<uint32_t>(kExtendedSection)};
  const size_t symndxOffset = appendBytes(symndxEntries, sizeof(symndxEntries));

  constexpr std::string_view kStrings{
      "\0undef\0abs\0common\0xundef\0nullsec\0xvalid\0", 40};
  const size_t strtabOffset = appendBytes(kStrings.data(), kStrings.size());

  ElfPhdr phdr{};
  phdr.p_type = PT_LOAD;
  phdr.p_flags = PF_R;
  phdr.p_offset = 0;
  phdr.p_filesz = bytes.size();
  phdr.p_memsz = bytes.size();
  phdr.p_align = 0x1000;

  std::vector<ElfShdr> shdrs(kSectionCount);
  // SHT_PROGBITS at index 0 ensures valueAt would succeed on index 0 if any
  // SHN_UNDEF guard were removed.
  shdrs[0].sh_type = SHT_PROGBITS;
  shdrs[0].sh_size = kSectionCount;
  shdrs[kSymtab].sh_type = SHT_SYMTAB;
  shdrs[kSymtab].sh_offset = symtabOffset;
  shdrs[kSymtab].sh_size = sizeof(syms);
  shdrs[kSymtab].sh_link = kStrtab;
  shdrs[kSymtab].sh_entsize = sizeof(ElfSym);
  shdrs[kSymtab].sh_addralign = alignof(ElfSym);
  // Decoy SHT_SYMTAB_SHNDX preceding kSymndx with a mismatched sh_link so
  // getSymbolSection must match sh_link == kSymtab.
  shdrs[kWrongSymndx].sh_type = SHT_SYMTAB_SHNDX;
  shdrs[kWrongSymndx].sh_offset = wrongSymndxOffset;
  shdrs[kWrongSymndx].sh_size = sizeof(wrongSymndxEntries);
  shdrs[kWrongSymndx].sh_link = kStrtab;
  shdrs[kWrongSymndx].sh_entsize = sizeof(uint32_t);
  shdrs[kWrongSymndx].sh_addralign = alignof(uint32_t);
  shdrs[kSymndx].sh_type = SHT_SYMTAB_SHNDX;
  shdrs[kSymndx].sh_offset = symndxOffset;
  shdrs[kSymndx].sh_size = sizeof(symndxEntries);
  shdrs[kSymndx].sh_link = kSymtab;
  shdrs[kSymndx].sh_entsize = sizeof(uint32_t);
  shdrs[kSymndx].sh_addralign = alignof(uint32_t);
  shdrs[kStrtab].sh_type = SHT_STRTAB;
  shdrs[kStrtab].sh_offset = strtabOffset;
  shdrs[kStrtab].sh_size = kStrings.size();
  // Non-zero SHT_NULL section with valid-looking addr/offset/size so only
  // valueAt's sh_type == SHT_NULL guard rejects it.
  shdrs[kNullSection].sh_type = SHT_NULL;
  shdrs[kNullSection].sh_flags = SHF_ALLOC;
  shdrs[kNullSection].sh_addr = kDataAddr;
  shdrs[kNullSection].sh_offset = dataOffset;
  shdrs[kNullSection].sh_size = sizeof(payload);
  // Real sections sitting at reserved indices SHN_ABS and SHN_COMMON.
  constexpr size_t kReservedIndices[] = {SHN_ABS, SHN_COMMON};
  for (const size_t idx : kReservedIndices) {
    shdrs[idx].sh_type = SHT_PROGBITS;
    shdrs[idx].sh_flags = SHF_ALLOC;
    shdrs[idx].sh_addr = kDataAddr;
    shdrs[idx].sh_offset = dataOffset;
    shdrs[idx].sh_size = sizeof(payload);
  }
  // Readable decoy section at literal SHN_XINDEX (0xffff) matching syms[6]'s
  // address with a different payload so the 1-arg overload cannot pass merely
  // by falling past the section table, and 2-arg resolution cannot confuse
  // literal 0xffff with kExtendedSection.
  shdrs[SHN_XINDEX].sh_type = SHT_PROGBITS;
  shdrs[SHN_XINDEX].sh_flags = SHF_ALLOC;
  shdrs[SHN_XINDEX].sh_addr = kExtendedAddr;
  shdrs[SHN_XINDEX].sh_offset = dataOffset;
  shdrs[SHN_XINDEX].sh_size = sizeof(payload);
  // True >16-bit extended section index with distinct address and payload.
  shdrs[kExtendedSection].sh_type = SHT_PROGBITS;
  shdrs[kExtendedSection].sh_flags = SHF_ALLOC;
  shdrs[kExtendedSection].sh_addr = kExtendedAddr;
  shdrs[kExtendedSection].sh_offset = extendedDataOffset;
  shdrs[kExtendedSection].sh_size = sizeof(extendedPayload);

  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(ElfEhdr), &phdr, sizeof(phdr));
  std::memcpy(
      bytes.data() + sizeof(ElfEhdr) + sizeof(ElfPhdr),
      shdrs.data(),
      shdrs.size() * sizeof(ElfShdr));

  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  using ValueBytes = std::array<uint8_t, sizeof(uint64_t)>;
  const ElfShdr* symtab = elfFile.getSectionByIndex(kSymtab);
  ASSERT_NE(nullptr, symtab);
  size_t rejected = 0;
  size_t resolvedExtended = 0;
  elfFile.iterateSymbols(*symtab, [&](const ElfSym& sym) {
    if (sym.st_name == 0) {
      return false;
    }
    EXPECT_EQ(nullptr, elfFile.getSymbolValue<uint32_t>(&sym));
    if (sym.st_name == 33) {
      ++resolvedExtended;
      const auto* val = elfFile.getSymbolValue<ValueBytes>(symtab, &sym);
      EXPECT_NE(nullptr, val);
      if (val != nullptr) {
        uint64_t actual = 0;
        std::memcpy(&actual, val->data(), sizeof(actual));
        EXPECT_EQ(extendedPayload, actual);
      }
      return false;
    }
    ++rejected;
    EXPECT_EQ(nullptr, elfFile.getSymbolValue<uint32_t>(symtab, &sym));
    return false;
  });
  EXPECT_EQ(5, rejected);
  EXPECT_EQ(1, resolvedExtended);
}

TEST_F(ElfTest, SymbolsByNameSkipsUndefinedSymbols) {
  constexpr size_t kDynsym = 1;
  constexpr size_t kSymtab = 2;
  constexpr size_t kData = 3;
  constexpr size_t kStrtab = 4;
  constexpr size_t kSectionCount = 5;

  auto bytes = relocatableElf(kSectionCount);
  auto appendBytes = [&](const void* data, size_t size) {
    const size_t offset = bytes.size();
    bytes.resize(offset + size);
    std::memcpy(bytes.data() + offset, data, size);
    return offset;
  };

  ElfSym dynsyms[3]{};
  dynsyms[1].st_name = 1; // "target" (undefined import in .dynsym)
  dynsyms[1].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_FUNC);
  dynsyms[1].st_shndx = SHN_UNDEF;
  dynsyms[2].st_name = 8; // "only_undef" (undefined only)
  dynsyms[2].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_FUNC);
  dynsyms[2].st_shndx = SHN_UNDEF;
  const size_t dynsymOffset = appendBytes(dynsyms, sizeof(dynsyms));

  ElfSym syms[2]{};
  syms[1].st_name = 1; // "target" (defined in .symtab)
  syms[1].st_info = ELF32_ST_INFO(STB_GLOBAL, STT_FUNC);
  syms[1].st_shndx = kData;
  syms[1].st_value = 0x1000;
  syms[1].st_size = 16;
  const size_t symtabOffset = appendBytes(syms, sizeof(syms));

  const uint8_t code[16]{};
  const size_t dataOffset = appendBytes(code, sizeof(code));

  constexpr std::string_view kStrings{"\0target\0only_undef\0", 19};
  const size_t strtabOffset = appendBytes(kStrings.data(), kStrings.size());

  ElfShdr shdrs[kSectionCount]{};
  shdrs[kDynsym].sh_type = SHT_DYNSYM;
  shdrs[kDynsym].sh_offset = dynsymOffset;
  shdrs[kDynsym].sh_size = sizeof(dynsyms);
  shdrs[kDynsym].sh_link = kStrtab;
  shdrs[kDynsym].sh_entsize = sizeof(ElfSym);
  shdrs[kSymtab].sh_type = SHT_SYMTAB;
  shdrs[kSymtab].sh_offset = symtabOffset;
  shdrs[kSymtab].sh_size = sizeof(syms);
  shdrs[kSymtab].sh_link = kStrtab;
  shdrs[kSymtab].sh_entsize = sizeof(ElfSym);
  shdrs[kData].sh_type = SHT_PROGBITS;
  shdrs[kData].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
  shdrs[kData].sh_addr = 0x1000;
  shdrs[kData].sh_offset = dataOffset;
  shdrs[kData].sh_size = sizeof(code);
  shdrs[kStrtab].sh_type = SHT_STRTAB;
  shdrs[kStrtab].sh_offset = strtabOffset;
  shdrs[kStrtab].sh_size = kStrings.size();
  std::memcpy(bytes.data() + sizeof(ElfEhdr), shdrs, sizeof(shdrs));

  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  const std::vector<std::string> names{"target", "only_undef"};
  const auto found = elfFile.getSymbolsByName(names);
  ASSERT_NE(nullptr, found.at("target").first);
  ASSERT_NE(nullptr, found.at("target").second);
  EXPECT_EQ(SHT_SYMTAB, found.at("target").first->sh_type);
  EXPECT_EQ(kData, found.at("target").second->st_shndx);
  EXPECT_EQ(nullptr, found.at("only_undef").first);
  EXPECT_EQ(nullptr, found.at("only_undef").second);
}

TEST_F(ElfTest, ExtendedSectionIndexRejectsDetachedSymtab) {
  folly::test::TemporaryFile tmpFile;
  // The section count is file-controlled and need not fit in the file.
  const auto bytes =
      xindexElf({.extendedSectionCount = std::numeric_limits<uint64_t>::max()});
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  const ElfShdr* symtab = elfFile.getSectionByIndex(1);
  ASSERT_NE(nullptr, symtab);
  ASSERT_EQ(SHT_SYMTAB, symtab->sh_type);
  const auto body = elfFile.getSectionBody(*symtab);
  ASSERT_EQ(2 * sizeof(ElfSym), body.size());
  const auto* symbol =
      reinterpret_cast<const ElfSym*>(body.data() + sizeof(ElfSym));
  ASSERT_EQ(SHN_XINDEX, symbol->st_shndx);

  // A copy of the header is not one of the file's section headers.
  const ElfShdr detached = *symtab;
  EXPECT_EQ(nullptr, elfFile.getSymbolValue<uint64_t>(&detached, symbol));
}

TEST_F(ElfTest, UnopenedFileDegradesGracefully) {
  ElfFile unopened;
  EXPECT_EQ(ET_NONE, unopened.elfHeader().e_type);
  EXPECT_EQ(0U, unopened.getBaseAddress());
  EXPECT_EQ(nullptr, unopened.getSectionByIndex(0));
  EXPECT_EQ(nullptr, unopened.getSectionByName(".text"));
  EXPECT_EQ(nullptr, unopened.getSymbolByName("main").first);
  EXPECT_EQ(nullptr, unopened.iterateSections([](const ElfShdr&) {
    return true;
  }));
  EXPECT_EQ(nullptr, unopened.iterateProgramHeaders([](const ElfPhdr&) {
    return true;
  }));

  ElfFile failed;
  EXPECT_NE(ElfFile::kSuccess, failed.openNoThrow("/nonexistent-elf-file"));
  EXPECT_EQ(ET_NONE, failed.elfHeader().e_type);
  EXPECT_EQ(nullptr, failed.getSectionByName(".text"));
  EXPECT_EQ(nullptr, failed.getSymbolByName("main").first);
}

TEST_F(ElfTest, RejectedFileDegradesGracefully) {
  folly::test::TemporaryFile tmpFile;
  const std::string contents(128, 'X');
  folly::writeFull(tmpFile.fd(), contents.data(), contents.size());

  ElfFile rejected;
  ASSERT_EQ(
      ElfFile::kInvalidElfFile,
      rejected.openNoThrow(tmpFile.path().c_str()).code);

  // The file was mapped before it was rejected; no offset is in bounds now.
  ElfShdr strtab{};
  strtab.sh_type = SHT_STRTAB;
  strtab.sh_offset = 1;
  strtab.sh_size = 2;
  EXPECT_TRUE(rejected.getSectionBody(strtab).empty());
  EXPECT_EQ(nullptr, rejected.getString(strtab, 0));
}

TEST_F(ElfTest, ElfHasDotDotSegment) {
  using folly::symbolizer::detail::elfHasDotDotSegment;
  EXPECT_FALSE(elfHasDotDotSegment(""));
  EXPECT_FALSE(elfHasDotDotSegment("unit.dwo"));
  EXPECT_FALSE(elfHasDotDotSegment("/build/unit.dwo"));
  EXPECT_FALSE(elfHasDotDotSegment("..."));
  EXPECT_FALSE(elfHasDotDotSegment("..foo"));
  EXPECT_FALSE(elfHasDotDotSegment("foo.."));
  EXPECT_FALSE(elfHasDotDotSegment("a/.../b"));
  EXPECT_TRUE(elfHasDotDotSegment(".."));
  EXPECT_TRUE(elfHasDotDotSegment("../escape.dwo"));
  EXPECT_TRUE(elfHasDotDotSegment("/build/../escape"));
  EXPECT_TRUE(elfHasDotDotSegment("a/../b"));
  EXPECT_TRUE(elfHasDotDotSegment("a/.."));
  EXPECT_TRUE(elfHasDotDotSegment("/.."));
}

TEST_F(ElfTest, OpenAndFollowFindsDebugFileBesideBareName) {
  folly::test::ChangeToTempDir cwd;
  ASSERT_TRUE(folly::writeFile(debugLinkElf("main.debug"), "main.elf"));
  ASSERT_TRUE(folly::writeFile(relocatableElf(), "main.debug"));

  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openAndFollow("main.elf"));
  EXPECT_THAT(elfFile.filepath(), testing::EndsWith("main.debug"));
}

TEST_F(ElfTest, OpenAndFollowKeepsAbsoluteDebugLinkUnderBareNameDirectory) {
  folly::test::ChangeToTempDir cwd;
  folly::test::TemporaryDirectory outside;
  const auto target = (outside.path() / "target.debug").string();
  ASSERT_TRUE(folly::writeFile(relocatableElf(), target.c_str()));
  ASSERT_TRUE(folly::writeFile(debugLinkElf(target), "main.elf"));

  // The link resolves under the current directory, where it does not exist.
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openAndFollow("main.elf"));
  EXPECT_STREQ("main.elf", elfFile.filepath());
}

TEST_F(ElfTest, OpenFifoFailsWithoutBlocking) {
  folly::test::TemporaryDirectory dir("elf_test");
  const auto fifo = dir.path() / "fifo";
  ASSERT_EQ(0, ::mkfifo(fifo.c_str(), 0600));
  ElfFile file;
  EXPECT_EQ(ElfFile::kInvalidElfFile, file.openNoThrow(fifo.c_str()));
}

TEST_F(ElfTest, SymbolsByNameSuccess) {
  std::vector<std::string> names = {"sum_func", "sub_func"};
  auto result = elfFile_.getSymbolsByName(names, {STT_FUNC});

  EXPECT_EQ(names.size(), result.size());
  EXPECT_TRUE(result.contains("sum_func"));
  EXPECT_TRUE(result.contains("sub_func"));

  const auto& sumFuncSymbol = result.at("sum_func");
  EXPECT_NE(nullptr, sumFuncSymbol.first);
  EXPECT_NE(nullptr, sumFuncSymbol.second);

  const auto& subFuncSymbol = result.at("sub_func");
  EXPECT_NE(nullptr, subFuncSymbol.first);
  EXPECT_NE(nullptr, subFuncSymbol.second);
}

TEST_F(ElfTest, SymbolsByNamePartial) {
  std::vector<std::string> names = {"sum_func", "sub_func", "foo_func"};
  auto result = elfFile_.getSymbolsByName(names, {STT_FUNC});

  EXPECT_EQ(names.size(), result.size());
  EXPECT_TRUE(result.contains("sum_func"));
  EXPECT_TRUE(result.contains("sub_func"));
  EXPECT_TRUE(result.contains("foo_func"));

  const auto& fooFuncSymbol = result.at("foo_func");
  EXPECT_EQ(nullptr, fooFuncSymbol.first);
  EXPECT_EQ(nullptr, fooFuncSymbol.second);
}

TEST_F(ElfTest, SymbolsByNamePropagatesAllocationFailure) {
  struct FailingSymbolName {
    [[noreturn]] operator std::string() const { throw std::bad_alloc(); }
  };
  const std::array<FailingSymbolName, 1> names{};

  EXPECT_THROW(elfFile_.getSymbolsByName(names), std::bad_alloc);
}

TEST_F(ElfTest, SymbolsByNameEmpty) {
  std::vector<std::string> names;
  auto result = elfFile_.getSymbolsByName(names, {STT_FUNC});

  EXPECT_EQ(0, result.size());
  EXPECT_EQ(names.size(), result.size());
}

TEST_F(ElfTest, iterateProgramHeaders) {
  auto phdr = elfFile_.iterateProgramHeaders([](auto& h) {
    return h.p_type == PT_LOAD;
  });
  EXPECT_NE(nullptr, phdr);
  EXPECT_GE(phdr->p_filesz, 0);
  auto body = elfFile_.getSegmentBody(*phdr);
  EXPECT_EQ(body.size(), phdr->p_filesz);
}

TEST_F(ElfTest, NoProgramHeadersReturnsNull) {
  auto bytes = relocatableElf();
  auto header = readHeader(bytes);
  header.e_phnum = 0;
  overwriteHeader(bytes, header);
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  EXPECT_EQ(nullptr, elfFile.iterateProgramHeaders([](const ElfPhdr&) {
    return true;
  }));
}

TEST_F(ElfTest, TinyNonElfFile) {
  folly::test::TemporaryFile tmpFile;
  const static std::string_view contents = "!";
  folly::writeFull(tmpFile.fd(), contents.data(), contents.size());

  ElfFile elfFile;
  auto res = elfFile.openNoThrow(tmpFile.path().c_str());
  EXPECT_EQ(ElfFile::kInvalidElfFile, res.code);
  EXPECT_STREQ("not an ELF file (too short)", res.msg);
}

TEST_F(ElfTest, TruncatedElfHeaderIsRejected) {
  folly::test::TemporaryFile tmpFile;
  const std::array<uint8_t, SELFMAG> contents{
      ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3};
  folly::writeFull(tmpFile.fd(), contents.data(), contents.size());

  ElfFile elfFile;
  const auto result = elfFile.openNoThrow(tmpFile.path().c_str());

  EXPECT_EQ(ElfFile::kInvalidElfFile, result.code);
  EXPECT_STREQ("not an ELF file (too short)", result.msg);
}

TEST_F(ElfTest, ThrowingOpenReportsMalformedElf) {
  folly::test::TemporaryFile tmpFile;
  const std::array<uint8_t, SELFMAG> contents{
      ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3};
  folly::writeFull(tmpFile.fd(), contents.data(), contents.size());

  EXPECT_THROW(ElfFile(tmpFile.path().c_str()), std::runtime_error);
}

TEST_F(ElfTest, InvalidExtendedSectionMetadataReturnsNoSections) {
  auto bytes = relocatableElf();
  auto header = readHeader(bytes);
  header.e_shnum = 0;
  header.e_shoff = bytes.size() - 1;
  header.e_shstrndx = SHN_XINDEX;
  overwriteHeader(bytes, header);
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  EXPECT_EQ(nullptr, elfFile.getSectionByIndex(0));
  EXPECT_EQ(nullptr, elfFile.getSectionByName(".text"));
  EXPECT_EQ(nullptr, elfFile.iterateSections([](const ElfShdr&) {
    return true;
  }));
}

TEST_F(ElfTest, InvalidSectionIndexReturnsNull) {
  const auto bytes = relocatableElf();
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  EXPECT_EQ(nullptr, elfFile.getSectionByIndex(1));
  EXPECT_EQ(
      nullptr, elfFile.getSectionByIndex(std::numeric_limits<size_t>::max()));
}

TEST_F(ElfTest, OutOfBoundsSectionAndSegmentBodiesAreEmpty) {
  const auto bytes = relocatableElf();
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));
  ElfShdr section{};
  section.sh_type = SHT_PROGBITS;
  section.sh_offset = bytes.size();
  section.sh_size = 1;
  ElfPhdr segment{};
  segment.p_offset = bytes.size();
  segment.p_filesz = 1;

  EXPECT_TRUE(elfFile.getSectionBody(section).empty());
  EXPECT_TRUE(elfFile.getSegmentBody(segment).empty());
}

TEST_F(ElfTest, MalformedStringTablesReturnNull) {
  const auto bytes = relocatableElf();
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));
  ElfShdr stringTable{};
  stringTable.sh_type = SHT_STRTAB;
  stringTable.sh_offset = bytes.size();
  stringTable.sh_size = 1;

  EXPECT_EQ(nullptr, elfFile.getString(stringTable, 0));
  stringTable.sh_offset = sizeof(ElfEhdr);
  EXPECT_EQ(nullptr, elfFile.getString(stringTable, 1));
  stringTable.sh_type = SHT_PROGBITS;
  EXPECT_EQ(nullptr, elfFile.getString(stringTable, 0));
}

TEST_F(ElfTest, InvalidSectionEntrySizeReturnsNull) {
  const auto bytes = relocatableElf();
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));
  ElfShdr section{};
  section.sh_entsize = 1;
  section.sh_size = 1;

  EXPECT_EQ(
      nullptr,
      elfFile.iterateSectionEntries<ElfSym>(section, [](const ElfSym&) {
        return false;
      }));
}

TEST_F(ElfTest, EmptySectionEntriesReturnNull) {
  const auto bytes = relocatableElf();
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));
  ElfShdr section{};
  section.sh_entsize = sizeof(ElfSym);
  section.sh_size = 0;

  EXPECT_EQ(
      nullptr,
      elfFile.iterateSectionEntries<ElfSym>(section, [](const ElfSym&) {
        return false;
      }));
}

TEST_F(ElfTest, SectionEntriesIgnoreTrailingPartialEntry) {
  auto bytes = relocatableElf();
  const auto entriesOffset = bytes.size();
  bytes.resize(entriesOffset + sizeof(ElfSym) + 1);
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));
  ElfShdr section{};
  section.sh_offset = entriesOffset;
  section.sh_size = sizeof(ElfSym) + 1;
  section.sh_entsize = sizeof(ElfSym);
  size_t entries = 0;

  elfFile.iterateSectionEntries<ElfSym>(section, [&](const ElfSym&) {
    ++entries;
    return false;
  });

  EXPECT_EQ(1, entries);
}

TEST_F(ElfTest, SectionAddressRangeDoesNotOverflow) {
  auto bytes = relocatableElf(2);
  ElfShdr section{};
  section.sh_type = SHT_PROGBITS;
  section.sh_flags = SHF_ALLOC;
  section.sh_addr = std::numeric_limits<ElfW(Addr)>::max() - 1;
  section.sh_size = 4;
  std::memcpy(
      bytes.data() + sizeof(ElfEhdr) + sizeof(ElfShdr),
      &section,
      sizeof(section));
  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  EXPECT_NE(
      nullptr,
      elfFile.getSectionContainingAddress(
          std::numeric_limits<ElfW(Addr)>::max()));
}

TEST_F(ElfTest, SectionContainingAddressSkipsNullAndNonAllocSections) {
  constexpr size_t kSectionCount = 4;
  // Build an executable ELF with e_shnum == 0 (section 0 holds section count
  // >= sizeof(uint32_t) in sh_size), a non-SHF_ALLOC section at sh_addr == 0,
  // an SHT_NULL section with SHF_ALLOC set at 0x2000 (isolating sh_type from
  // sh_flags), and a valid SHF_ALLOC section at 0x4000.
  ElfFile source(kDefaultElf);
  auto header = source.elfHeader();
  header.e_type = ET_EXEC;
  header.e_phoff = sizeof(ElfEhdr);
  header.e_phnum = 1;
  header.e_phentsize = sizeof(ElfPhdr);
  header.e_shoff = sizeof(ElfEhdr) + sizeof(ElfPhdr);
  header.e_shentsize = sizeof(ElfShdr);
  header.e_shnum = 0; // extended numbering in section 0's sh_size
  header.e_shstrndx = SHN_UNDEF;

  std::vector<uint8_t> bytes(
      sizeof(ElfEhdr) + sizeof(ElfPhdr) + kSectionCount * sizeof(ElfShdr) + 64,
      0);
  const size_t dataOffset =
      sizeof(ElfEhdr) + sizeof(ElfPhdr) + kSectionCount * sizeof(ElfShdr);

  ElfPhdr phdr{};
  phdr.p_type = PT_LOAD;
  phdr.p_flags = PF_R;
  phdr.p_offset = 0;
  phdr.p_filesz = bytes.size();
  phdr.p_memsz = bytes.size();
  phdr.p_align = 0x1000;

  ElfShdr shdrs[kSectionCount]{};
  shdrs[0].sh_type = SHT_NULL;
  shdrs[0].sh_size = kSectionCount;
  shdrs[1].sh_type = SHT_PROGBITS;
  shdrs[1].sh_flags = SHF_WRITE; // non-zero flags without SHF_ALLOC
  shdrs[1].sh_addr = 0;
  shdrs[1].sh_offset = dataOffset;
  shdrs[1].sh_size = 64;
  shdrs[2].sh_type = SHT_NULL;
  shdrs[2].sh_flags = SHF_ALLOC; // SHT_NULL even with SHF_ALLOC set
  shdrs[2].sh_addr = 0x2000;
  shdrs[2].sh_offset = dataOffset;
  shdrs[2].sh_size = 16;
  shdrs[3].sh_type = SHT_PROGBITS;
  shdrs[3].sh_flags = SHF_ALLOC | SHF_WRITE;
  shdrs[3].sh_addr = 0x4000;
  shdrs[3].sh_offset = dataOffset;
  shdrs[3].sh_size = 16;

  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(ElfEhdr), &phdr, sizeof(phdr));
  std::memcpy(
      bytes.data() + sizeof(ElfEhdr) + sizeof(ElfPhdr), shdrs, sizeof(shdrs));

  folly::test::TemporaryFile tmpFile;
  folly::writeFull(tmpFile.fd(), bytes.data(), bytes.size());
  ElfFile elfFile;
  ASSERT_EQ(ElfFile::kSuccess, elfFile.openNoThrow(tmpFile.path().c_str()));

  // Must not match SHT_NULL section 0 (sh_size == 4), non-alloc section 1
  // (sh_addr == 0, sh_size == 64), or SHT_NULL+SHF_ALLOC section 2
  // (sh_addr == 0x2000). Querying address 32 sits outside section 0's range so
  // section 0 cannot shadow section 1 in getAddressValue.
  EXPECT_EQ(nullptr, elfFile.getSectionContainingAddress(0));
  EXPECT_EQ(nullptr, elfFile.getSectionContainingAddress(2));
  EXPECT_EQ(nullptr, elfFile.getSectionContainingAddress(32));
  EXPECT_EQ(nullptr, elfFile.getSectionContainingAddress(0x2004));
  EXPECT_EQ(nullptr, elfFile.getAddressValue<uint32_t>(0));
  EXPECT_EQ(nullptr, elfFile.getAddressValue<uint32_t>(32));
  EXPECT_EQ(nullptr, elfFile.getAddressValue<uint32_t>(0x2000));

  const auto* allocSection = elfFile.getSectionContainingAddress(0x4004);
  ASSERT_NE(nullptr, allocSection);
  EXPECT_EQ(0x4000, allocSection->sh_addr);
}

TEST_F(ElfTest, NonElfScript) {
  folly::test::TemporaryFile tmpFile;
  const static std::string_view contents =
      "#!/bin/sh\necho I'm small non-ELF executable\n";
  folly::writeFull(tmpFile.fd(), contents.data(), contents.size());

  ElfFile elfFile;
  auto res = elfFile.openNoThrow(tmpFile.path().c_str());
  EXPECT_EQ(ElfFile::kInvalidElfFile, res.code);
  EXPECT_STREQ("invalid ELF magic", res.msg);
}

TEST_F(ElfTest, FailToOpenLargeFilename) {
  // ElfFile used to segfault if it failed to open large filenames
  folly::test::TemporaryDirectory tmpDir;
  auto elfFile = std::make_unique<ElfFile>(); // on the heap so asan can see it
  auto const largeNonExistingName = (tmpDir.path() / std::string(1000, 'x'));
  ASSERT_EQ(
      ElfFile::kSystemError,
      elfFile->openNoThrow(largeNonExistingName.c_str()));
  ASSERT_EQ(
      ElfFile::kSystemError,
      elfFile->openNoThrow(largeNonExistingName.c_str()));
  EXPECT_EQ(ElfFile::kSuccess, elfFile->openNoThrow(kDefaultElf));
}

TEST(TestGetNoteGnuBuildId, SimpleElf) {
  auto const file =
      folly::test::find_resource("folly/debugging/symbolizer/test/simple_elf");
  ASSERT_TRUE(std::filesystem::exists(file.c_str())) << file.c_str();
  ElfFile elfFile = ElfFile(file.c_str());
  auto noteMaybe = elfFile.getNoteGnuBuildId();
  ASSERT_TRUE(([&]() {
    return noteMaybe.hasError()
        ? testing::AssertionFailure()
            << ElfFile::FindNoteError::getErrorMessage(noteMaybe.error())
        : testing::AssertionSuccess();
  })());

  auto note = noteMaybe.value();
  EXPECT_EQ(4, note.size());
  EXPECT_THAT(note, ::testing::ElementsAreArray({0xDE, 0xAD, 0xBE, 0xEF}));
}

TEST(TestNoteParsing, UnpaddedFinalDescriptor) {
  constexpr std::array<uint8_t, 6> kBuildId{0xba, 0xdf, 0xac, 0xed, 0xec, 0xaf};
  alignas(ElfNhdr) std::array<uint8_t, sizeof(ElfNhdr) + 4 + kBuildId.size()>
      bytes{};
  const ElfNhdr header{
      .n_namesz = 4,
      .n_descsz = kBuildId.size(),
      .n_type = NT_GNU_BUILD_ID,
  };
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(header), "GNU", 4);
  std::memcpy(bytes.data() + sizeof(header) + 4, kBuildId.data(), 6);

  auto result = ElfFile::Note::parse(bytes);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(bytes.size(), result->size());
  EXPECT_EQ("GNU", std::string_view(result->getName()));
  EXPECT_THAT(result->getDesc(), ::testing::ElementsAreArray(kBuildId));
}

TEST(TestNoteParsing, DescriptorExcludesPadding) {
  constexpr std::array<uint8_t, 6> kBuildId{0xba, 0xdf, 0xac, 0xed, 0xec, 0xaf};
  alignas(ElfNhdr) std::array<uint8_t, sizeof(ElfNhdr) + 4 + 8> bytes{};
  const ElfNhdr header{
      .n_namesz = 4,
      .n_descsz = kBuildId.size(),
      .n_type = NT_GNU_BUILD_ID,
  };
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(header), "GNU", 4);
  std::memcpy(bytes.data() + sizeof(header) + 4, kBuildId.data(), 6);

  auto result = ElfFile::Note::parse(bytes);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(bytes.size(), result->size());
  EXPECT_THAT(result->getDesc(), ::testing::ElementsAreArray(kBuildId));
}

TEST(TestNoteParsing, RejectsUnterminatedName) {
  alignas(ElfNhdr) std::array<uint8_t, sizeof(ElfNhdr) + 4> bytes{};
  const ElfNhdr header{
      .n_namesz = 4,
      .n_descsz = 0,
      .n_type = NT_GNU_BUILD_ID,
  };
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(header), "GNU!", 4);

  auto result = ElfFile::Note::parse(bytes);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(
      ElfFile::FindNoteFailureCode::NoteUndersized, result.error().failureCode);
}

TEST(TestNoteParsing, RejectsTruncatedDescriptor) {
  // n_descsz claims 16 bytes, but only 6 follow the name.
  constexpr std::array<uint8_t, 6> kBuildId{0xba, 0xdf, 0xac, 0xed, 0xec, 0xaf};
  alignas(ElfNhdr) std::array<uint8_t, sizeof(ElfNhdr) + 4 + kBuildId.size()>
      bytes{};
  const ElfNhdr header{
      .n_namesz = 4,
      .n_descsz = 16,
      .n_type = NT_GNU_BUILD_ID,
  };
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(header), "GNU", 4);
  std::memcpy(
      bytes.data() + sizeof(header) + 4, kBuildId.data(), kBuildId.size());

  auto result = ElfFile::Note::parse(bytes);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(
      ElfFile::FindNoteFailureCode::NoteUndersized, result.error().failureCode);
}

TEST(TestNoteParsing, RejectsPartialDescriptorPadding) {
  // A 6-byte descriptor needs 2 padding bytes; only 1 trailing byte follows.
  constexpr std::array<uint8_t, 6> kBuildId{0xba, 0xdf, 0xac, 0xed, 0xec, 0xaf};
  alignas(ElfNhdr)
      std::array<uint8_t, sizeof(ElfNhdr) + 4 + kBuildId.size() + 1>
          bytes{};
  const ElfNhdr header{
      .n_namesz = 4,
      .n_descsz = kBuildId.size(),
      .n_type = NT_GNU_BUILD_ID,
  };
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(header), "GNU", 4);
  std::memcpy(
      bytes.data() + sizeof(header) + 4, kBuildId.data(), kBuildId.size());

  auto result = ElfFile::Note::parse(bytes);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(
      ElfFile::FindNoteFailureCode::NoteUndersized, result.error().failureCode);
}

TEST(TestNoteParsing, RejectsUnalignedHeader) {
  alignas(ElfNhdr) std::array<uint8_t, sizeof(ElfNhdr) + 1> bytes{};
  const auto unaligned = std::span<const uint8_t>(bytes).subspan(1);

  const auto result = ElfFile::Note::parse(unaligned);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(
      ElfFile::FindNoteFailureCode::NoteUnaligned, result.error().failureCode);
}

TEST(TestNoteParsing, AcceptsNullPaddedName) {
  constexpr std::array<uint8_t, 4> kBuildId{0xde, 0xad, 0xbe, 0xef};
  alignas(ElfNhdr) std::array<uint8_t, sizeof(ElfNhdr) + 8 + kBuildId.size()>
      bytes{};
  const ElfNhdr header{
      .n_namesz = 8,
      .n_descsz = kBuildId.size(),
      .n_type = NT_GNU_BUILD_ID,
  };
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + sizeof(header), "GNU", 3);
  std::memcpy(
      bytes.data() + sizeof(header) + 8, kBuildId.data(), kBuildId.size());

  auto result = ElfFile::Note::parse(bytes);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ("GNU", std::string_view(result->getName()));
  EXPECT_THAT(result->getDesc(), ::testing::ElementsAreArray(kBuildId));
}

TEST(TestNoteSectionIteration, SimpleElf) {
  auto const file =
      folly::test::find_resource("folly/debugging/symbolizer/test/simple_elf");
  EXPECT_TRUE(std::filesystem::exists(file.c_str())) << file.c_str();
  ElfFile elfFile = ElfFile(file.c_str());
  const auto* shdr = elfFile.getSectionByName(".note.gnu.build-id");
  EXPECT_NE(nullptr, shdr);

  std::vector<folly::Expected<ElfFile::Note, ElfFile::FindNoteError>>
      noteMaybes;
  noteMaybes.emplace_back(
      elfFile.iterateNotesInSections(shdr, [](const ElfFile::Note& note) {
        if (note.header()->n_type != NT_GNU_BUILD_ID) {
          return false;
        }

        auto expectedSize = folly::align_ceil(note.header()->n_namesz, 4) +
            folly::align_ceil(note.header()->n_descsz, 4);
        return note.body().size() == expectedSize;
      }));

  noteMaybes.emplace_back(
      elfFile.iterateNotesInSections(nullptr, [](const ElfFile::Note& note) {
        if (note.header()->n_type != NT_GNU_BUILD_ID) {
          return false;
        }

        auto expectedSize = folly::align_ceil(note.header()->n_namesz, 4) +
            folly::align_ceil(note.header()->n_descsz, 4);
        return note.body().size() == expectedSize;
      }));

  for (auto& noteMaybe : noteMaybes) {
    ASSERT_TRUE(([&]() {
      return noteMaybe.hasError()
          ? testing::AssertionFailure()
              << ElfFile::FindNoteError::getErrorMessage(noteMaybe.error())
          : testing::AssertionSuccess();
    })());

    ElfFile::Note note = *noteMaybe;
    ASSERT_NE(nullptr, note.header());
    EXPECT_EQ(note.getName(), "GNU");
    EXPECT_THAT(
        note.getDesc(), ::testing::ElementsAreArray({0xDE, 0xAD, 0xBE, 0xEF}));
  }
}

TEST(TestNoteSegmentIteration, SimpleElf) {
  auto const file =
      folly::test::find_resource("folly/debugging/symbolizer/test/simple_elf");
  EXPECT_TRUE(std::filesystem::exists(file.c_str())) << file.c_str();
  ElfFile elfFile = ElfFile(file.c_str());

  // PRStatus should always be in the segments
  auto noteMaybe =
      elfFile.iterateNotesInSegments(nullptr, [](const ElfFile::Note& note) {
        return note.header()->n_type == NT_PRSTATUS;
      });

  ASSERT_TRUE(([&]() {
    return noteMaybe.hasError()
        ? testing::AssertionFailure()
            << ElfFile::FindNoteError::getErrorMessage(noteMaybe.error())
        : testing::AssertionSuccess();
  })());

  auto note = *noteMaybe;
  ASSERT_NE(nullptr, note.header());
  EXPECT_EQ(note.getName(), "GNU");
  EXPECT_NE(0, note.getDesc().size());
}

TEST(TestNoteMultipleNoteSections, SimpleElf) {
  auto const file =
      folly::test::find_resource("folly/debugging/symbolizer/test/simple_elf");
  EXPECT_TRUE(std::filesystem::exists(file.c_str())) << file.c_str();
  ElfFile elfFile = ElfFile(file.c_str());
  std::vector<ElfFile::Note> notes;
  elfFile.iterateNotesInSections(nullptr, [&](const ElfFile::Note& note) {
    notes.push_back(note);
    return false;
  });

  EXPECT_NE(0, notes.size());
  for (const auto& noteEntry : notes) {
    EXPECT_NE(nullptr, noteEntry.header());
    EXPECT_NE(0, noteEntry.body().size());
    EXPECT_NE("", noteEntry.getName());
    EXPECT_NE(0, noteEntry.getDesc().size());
  }
}

TEST(TestShnXindex, LargeSectionCount) {
  // Synthetic ELF with 65536 sections, triggering SHN_XINDEX encoding:
  //   e_shnum = 0     (real count in section 0's sh_size)
  //   e_shstrndx = 0xFFFF  (real index in section 0's sh_link)
  // Verifies getSectionByName works when the section header string table
  // index requires SHN_XINDEX indirection.
  auto const file = folly::test::find_resource(
      "folly/debugging/symbolizer/test/test-xindex.o");
  ASSERT_TRUE(std::filesystem::exists(file.c_str())) << file.c_str();

  ElfFile elfFile;
  auto res = elfFile.openNoThrow(file.c_str());
  ASSERT_EQ(ElfFile::kSuccess, res.code) << res.msg;

  // .debug_str is at section index 65534 in the synthetic ELF.
  // If SHN_XINDEX is not handled, getSectionByName will fail because
  // e_shstrndx=0xFFFF is used as a literal index (out of bounds) and
  // e_shnum=0 makes iterateSections a no-op.
  const auto* debugStr = elfFile.getSectionByName(".debug_str");
  ASSERT_NE(nullptr, debugStr)
      << ".debug_str not found (SHN_XINDEX handling broken)";
  EXPECT_EQ(debugStr->sh_type, SHT_PROGBITS);
  EXPECT_GT(debugStr->sh_size, 0);

  const auto* shstrtab = elfFile.getSectionByName(".shstrtab");
  ASSERT_NE(nullptr, shstrtab)
      << ".shstrtab not found (SHN_XINDEX handling broken)";
  EXPECT_EQ(shstrtab->sh_type, SHT_STRTAB);
}

TEST(TestNoteParsing, SimpleElf) {
  uint8_t headerOnly[sizeof(ElfNhdr)];
  ElfNhdr header;
  header.n_namesz = 8;
  header.n_descsz = 4;
  memcpy(&headerOnly, &header, sizeof(ElfNhdr));
  auto noteMaybe = ElfFile::Note::parse(
      std::span<const uint8_t>(
          reinterpret_cast<const uint8_t*>(&headerOnly), sizeof(ElfNhdr)));
  EXPECT_TRUE(([&]() {
    return noteMaybe.hasError()
        ? testing::AssertionSuccess()
        : testing::AssertionFailure();
  })());
  auto& err = noteMaybe.error();
  EXPECT_TRUE(err.isDataCorruptionError());
  EXPECT_EQ(err.failureCode, ElfFile::FindNoteFailureCode::NoteUndersized);

  uint8_t smallerThanHeader[6];
  noteMaybe = ElfFile::Note::parse(
      std::span<const uint8_t>(
          reinterpret_cast<const uint8_t*>(&smallerThanHeader), 6));
  EXPECT_TRUE(([&]() {
    return noteMaybe.hasError()
        ? testing::AssertionSuccess()
        : testing::AssertionFailure();
  })());
  err = noteMaybe.error();
  EXPECT_TRUE(err.isDataCorruptionError());
  EXPECT_EQ(err.failureCode, ElfFile::FindNoteFailureCode::NoteUndersized);
}

TEST(TestFindNote, SimpleElf) {
  auto const file =
      folly::test::find_resource("folly/debugging/symbolizer/test/simple_elf");

  EXPECT_TRUE(std::filesystem::exists(file.c_str())) << file.c_str();
  ElfFile elfFile = ElfFile(file.c_str());
  const auto* shdr = elfFile.getSectionByName(".note.gnu.build-id");
  EXPECT_NE(nullptr, shdr);

  // There are multiple notes whose names are "GNU"
  // to avoid flakiness we just check the name. But below when we iterate
  // by type, we check the type and the name.
  std::string noteName = "GNU";
  {
    auto noteMaybe = elfFile.findNoteByName(noteName);
    ASSERT_TRUE(([&]() {
      return noteMaybe.hasError()
          ? testing::AssertionFailure()
              << ElfFile::FindNoteError::getErrorMessage(noteMaybe.error())
          : testing::AssertionSuccess();
    })());

    EXPECT_EQ(noteName, noteMaybe->getName());
  }
  {
    auto noteMaybe = elfFile.findNoteByType(NT_GNU_BUILD_ID);
    ASSERT_TRUE(([&]() {
      return noteMaybe.hasError()
          ? testing::AssertionFailure()
              << ElfFile::FindNoteError::getErrorMessage(noteMaybe.error())
          : testing::AssertionSuccess();
    })());

    EXPECT_EQ(noteName, noteMaybe->getName());
    EXPECT_EQ(NT_GNU_BUILD_ID, noteMaybe->header()->n_type);
  }
  {
    auto noteMaybe = elfFile.findNoteByType(NT_PRSTATUS);
    ASSERT_TRUE(([&]() {
      return noteMaybe.hasError()
          ? testing::AssertionFailure()
              << ElfFile::FindNoteError::getErrorMessage(noteMaybe.error())
          : testing::AssertionSuccess();
    })());

    EXPECT_EQ(noteName, noteMaybe->getName());
    EXPECT_EQ(NT_PRSTATUS, noteMaybe->header()->n_type);
  }
  {
    auto noteMaybe =
        elfFile.findNoteByType(std::numeric_limits<uint32_t>::max());
    EXPECT_TRUE(noteMaybe.hasError());
    EXPECT_FALSE(noteMaybe.error().isDataCorruptionError());
  }
  {
    auto noteMaybe = elfFile.findNoteByName("NOT_A_NOTE");
    EXPECT_TRUE(noteMaybe.hasError());
    EXPECT_FALSE(noteMaybe.error().isDataCorruptionError());
  }
}

namespace {

// This process's fds that are open on the file at `path`, in ascending order.
std::vector<int> fdsOpenOn(const char* path) {
  struct stat target{};
  std::vector<int> fds;
  if (::stat(path, &target) != 0) {
    return fds;
  }
  for (const auto& entry :
       std::filesystem::directory_iterator("/proc/self/fd")) {
    const int fd = std::stoi(entry.path().filename().string());
    struct stat st{};
    if (::fstat(fd, &st) == 0 && st.st_dev == target.st_dev &&
        st.st_ino == target.st_ino) {
      fds.push_back(fd);
    }
  }
  std::sort(fds.begin(), fds.end());
  return fds;
}

// What `fd` refers to in a child spawned (fork and exec) now: empty if the
// child did not inherit it.
std::string fdTargetInChild(int fd) {
  folly::Subprocess child(
      {"/bin/readlink", folly::to<std::string>("/proc/self/fd/", fd)},
      folly::Subprocess::Options().pipeStdout().stderrFd(
          folly::Subprocess::DEV_NULL));
  const auto target = child.communicate().first;
  child.wait();
  return folly::rtrimWhitespace(target).str();
}

} // namespace

// The symbolizer's ELF cache keeps its files open for the life of the
// process, so a helper the process later forks and execs must not inherit
// them.
TEST(ElfFileFd, NotInheritedByChildProcesses) {
  const auto binary = std::filesystem::read_symlink(kDefaultElf).string();
  {
    // The probe sees a descriptor a child inherits, and only that one.
    const folly::File inherited(kDefaultElf, O_RDONLY);
    EXPECT_EQ(binary, fdTargetInChild(inherited.fd()));
    const folly::File closeOnExec(kDefaultElf, O_RDONLY | O_CLOEXEC);
    EXPECT_EQ("", fdTargetInChild(closeOnExec.fd()));
  }

  const auto before = fdsOpenOn(kDefaultElf);
  ElfFile elfFile(kDefaultElf);
  const auto after = fdsOpenOn(kDefaultElf);
  std::vector<int> opened;
  std::set_difference(
      after.begin(),
      after.end(),
      before.begin(),
      before.end(),
      std::back_inserter(opened));
  ASSERT_EQ(1, opened.size());

  EXPECT_EQ("", fdTargetInChild(opened[0]));
}

#endif
