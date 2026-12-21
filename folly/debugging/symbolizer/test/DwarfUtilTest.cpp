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

#include <folly/debugging/symbolizer/Dwarf.h>
#include <folly/debugging/symbolizer/DwarfImpl.h>
#include <folly/debugging/symbolizer/DwarfLineNumberVM.h>
#include <folly/debugging/symbolizer/DwarfSection.h>
#include <folly/debugging/symbolizer/DwarfUtil.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <folly/FileUtil.h>
#include <folly/Utility.h>
#include <folly/Varint.h>
#include <folly/debugging/symbolizer/ElfCache.h>
#include <folly/lang/cstring_view.h>
#include <folly/portability/GTest.h>
#include <folly/portability/SysMman.h>
#include <folly/testing/TestUtil.h>

#if FOLLY_HAVE_DWARF && FOLLY_HAVE_ELF

namespace folly::symbolizer {
namespace {

template <typename T>
void append(std::vector<uint8_t>& bytes, T value) {
  const auto offset = bytes.size();
  bytes.resize(offset + sizeof(value));
  std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

template <typename T>
void overwrite(std::vector<uint8_t>& bytes, size_t offset, T value) {
  ASSERT_LE(offset + sizeof(value), bytes.size());
  std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

void appendULEB(std::vector<uint8_t>& bytes, uint64_t value) {
  const auto offset = bytes.size();
  bytes.resize(offset + folly::kMaxVarintLength64);
  const auto encodedSize = folly::encodeVarint(value, bytes.data() + offset);
  bytes.resize(offset + encodedSize);
}

CompilationUnit rangeUnit(
    uint8_t version,
    std::span<const uint8_t> debugRanges,
    std::span<const uint8_t> debugRnglists,
    std::span<const uint8_t> debugAddr = {}) {
  CompilationUnit cu{};
  cu.version = version;
  cu.addrSize = sizeof(uint64_t);
  cu.debugSections.debugRanges = debugRanges;
  cu.debugSections.debugRnglists = debugRnglists;
  cu.debugSections.debugAddr = debugAddr;
  return cu;
}

std::vector<uint8_t> dwarf4Header() {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, 7);
  append<uint16_t>(bytes, 4);
  append<uint32_t>(bytes, 0x1234);
  append<uint8_t>(bytes, sizeof(uintptr_t));
  return bytes;
}

std::vector<uint8_t> dwarf5SkeletonHeader() {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, std::numeric_limits<uint32_t>::max());
  append<uint64_t>(bytes, 20);
  append<uint16_t>(bytes, 5);
  append<uint8_t>(bytes, DW_UT_skeleton);
  append<uint8_t>(bytes, sizeof(uintptr_t));
  append<uint64_t>(bytes, 0x123456789abcdef0);
  append<uint64_t>(bytes, 0xfedcba9876543210);
  return bytes;
}

std::vector<uint8_t> dwpIndex(
    uint64_t dwoId, uint32_t unitIndex = 1, uint32_t version = 2) {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, version);
  append<uint32_t>(bytes, 5); // columns
  append<uint32_t>(bytes, 1); // units
  append<uint32_t>(bytes, 1); // buckets
  append<uint64_t>(bytes, dwoId);
  append<uint32_t>(bytes, unitIndex);
  append<uint32_t>(bytes, DW_SECT_INFO);
  append<uint32_t>(bytes, DW_SECT_ABBREV);
  append<uint32_t>(bytes, DW_SECT_STR_OFFSETS);
  append<uint32_t>(bytes, DW_SECT_RNGLISTS);
  append<uint32_t>(bytes, DW_SECT_LOCLISTS);
  append<uint32_t>(bytes, 0x10);
  append<uint32_t>(bytes, 0x20);
  append<uint32_t>(bytes, 0x30);
  append<uint32_t>(bytes, 0x40);
  append<uint32_t>(bytes, 0x50);
  return bytes;
}

std::vector<uint8_t> abbreviation(uint8_t tag = DW_TAG_compile_unit) {
  return {
      1,
      tag,
      DW_CHILDREN_yes,
      DW_AT_name,
      DW_FORM_string,
      0,
      0,
      0,
  };
}

// DWARF 4 split units carry their DWO ID in DW_AT_GNU_dwo_id, DWARF 5 in the
// unit header.
std::vector<uint8_t> splitUnitAbbreviation(uint16_t version) {
  if (version == 5) {
    return abbreviation();
  }
  std::vector<uint8_t> bytes{1, DW_TAG_compile_unit, DW_CHILDREN_yes};
  appendULEB(bytes, DW_AT_GNU_dwo_id);
  appendULEB(bytes, DW_FORM_data8);
  bytes.insert(bytes.end(), {0, 0, 0});
  return bytes;
}

std::vector<uint8_t> splitUnit(uint16_t version, uint64_t dwoId) {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, 0);
  append<uint16_t>(bytes, version);
  if (version == 5) {
    append<uint8_t>(bytes, DW_UT_split_compile);
    append<uint8_t>(bytes, sizeof(uintptr_t));
    append<uint32_t>(bytes, 0);
    append<uint64_t>(bytes, dwoId);
    appendULEB(bytes, 1);
    bytes.insert(bytes.end(), {'x', 0});
  } else {
    append<uint32_t>(bytes, 0);
    append<uint8_t>(bytes, sizeof(uintptr_t));
    appendULEB(bytes, 1);
    append<uint64_t>(bytes, dwoId);
  }
  bytes.push_back(0);
  overwrite<uint32_t>(bytes, 0, folly::to_narrow(bytes.size() - 4));
  return bytes;
}

class SparseSection {
 public:
  explicit SparseSection(size_t size)
      : size_(size),
        data_(mmap(
            nullptr,
            size,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
            -1,
            0)) {}
  SparseSection(const SparseSection&) = delete;
  SparseSection& operator=(const SparseSection&) = delete;
  ~SparseSection() {
    if (valid()) {
      munmap(data_, size_);
    }
  }

  bool valid() const { return data_ != MAP_FAILED; }
  void write(size_t offset, std::span<const uint8_t> bytes) {
    std::memcpy(
        static_cast<uint8_t*>(data_) + offset, bytes.data(), bytes.size());
  }
  std::span<const uint8_t> bytes() const {
    return {static_cast<const uint8_t*>(data_), size_};
  }

 private:
  size_t size_;
  void* data_;
};

TEST(DwarfImpl, RejectsUnsupportedRootTagWithoutAborting) {
  const std::vector<uint8_t> info{1};
  const auto abbrev = abbreviation(DW_TAG_partial_unit);
  CompilationUnits units{};
  auto& cu = units.mainCompilationUnit;
  cu.debugSections.debugInfo = info;
  cu.debugSections.debugAbbrev = abbrev;
  cu.size = static_cast<uint32_t>(info.size());
  cu.abbrevOffset = 0;
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL);
  SymbolizedFrame frame;

  EXPECT_FALSE(dwarf.findLocation(
      0, frame, std::span<SymbolizedFrame>{}, [](std::string_view) {}));
}

TEST(DwarfImpl, RejectsNonUnitRootTagWithoutAborting) {
  const std::vector<uint8_t> info{1};
  const auto abbrev = abbreviation(DW_TAG_subprogram);
  CompilationUnits units{};
  auto& cu = units.mainCompilationUnit;
  cu.debugSections.debugInfo = info;
  cu.debugSections.debugAbbrev = abbrev;
  cu.size = static_cast<uint32_t>(info.size());
  cu.abbrevOffset = 0;
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL);
  SymbolizedFrame frame;

  EXPECT_FALSE(dwarf.findLocation(
      0, frame, std::span<SymbolizedFrame>{}, [](std::string_view) {}));
}

// A compilation unit holding one inlined call tree, used to drive
// DwarfImpl::findLocation over hostile and well formed DIE trees.
constexpr uintptr_t kUnitLowPc = 0x1000;
constexpr uintptr_t kUnitHighPc = 0x2000;
constexpr uintptr_t kUnitAddress = 0x1500;
constexpr uint64_t kLineFromLineProgram = 1;

enum UnitAbbreviation : uint8_t {
  kCompileUnitCode = 1,
  kSubprogramCode = 2,
  kInlinedSubroutineCode = 3,
  kLexicalBlockCode = 4,
  kAbstractSubprogramCode = 5,
};

void appendCString(std::vector<uint8_t>& bytes, folly::cstring_view value) {
  if (!value.empty()) {
    bytes.insert(bytes.end(), value.begin(), value.end());
  }
  bytes.push_back(0);
}

void appendAbbreviation(
    std::vector<uint8_t>& bytes,
    uint64_t code,
    uint64_t tag,
    bool hasChildren,
    std::initializer_list<std::pair<uint64_t, uint64_t>> attributes) {
  appendULEB(bytes, code);
  appendULEB(bytes, tag);
  bytes.push_back(hasChildren ? DW_CHILDREN_yes : DW_CHILDREN_no);
  for (const auto& [name, form] : attributes) {
    appendULEB(bytes, name);
    appendULEB(bytes, form);
  }
  appendULEB(bytes, 0);
  appendULEB(bytes, 0);
}

struct SplitUnit {
  std::vector<uint8_t> info;
  std::vector<uint8_t> abbrev;
  std::vector<uint8_t> strings;
  std::vector<uint8_t> stringOffsets;

  DebugSections sections(const ElfFile* elf = nullptr) const {
    DebugSections result{};
    result.elf = elf;
    result.debugInfo = info;
    result.debugAbbrev = abbrev;
    result.debugStr = strings;
    result.debugStrOffsets = stringOffsets;
    return result;
  }
};

struct SplitPathOptions {
  bool indexedDirectory = false;
  bool indexedName = false;
  bool includeBase = false;
};

SplitUnit splitUnit(
    const std::string& directory,
    const std::string& name,
    SplitPathOptions options = {}) {
  SplitUnit unit;
  append<uint32_t>(unit.info, 0); // length is filled in below
  append<uint16_t>(unit.info, 5);
  append<uint8_t>(unit.info, DW_UT_skeleton);
  append<uint8_t>(unit.info, sizeof(uintptr_t));
  append<uint32_t>(unit.info, 0); // abbreviation offset
  append<uint64_t>(unit.info, 0x1234); // dwo id
  appendULEB(unit.info, 1);

  appendULEB(unit.abbrev, 1);
  appendULEB(unit.abbrev, DW_TAG_skeleton_unit);
  append<uint8_t>(unit.abbrev, DW_CHILDREN_no);
  appendULEB(unit.abbrev, DW_AT_comp_dir);
  appendULEB(
      unit.abbrev, options.indexedDirectory ? DW_FORM_strx1 : DW_FORM_string);
  appendULEB(unit.abbrev, DW_AT_dwo_name);
  appendULEB(unit.abbrev, options.indexedName ? DW_FORM_strx1 : DW_FORM_string);
  if (options.indexedDirectory || options.indexedName) {
    appendCString(unit.strings, directory);
    const auto nameOffset = unit.strings.size();
    appendCString(unit.strings, name);
    unit.stringOffsets.resize(8);
    append<uint32_t>(unit.stringOffsets, 0);
    append<uint32_t>(unit.stringOffsets, static_cast<uint32_t>(nameOffset));
  }
  if (options.indexedDirectory) {
    append<uint8_t>(unit.info, 0);
  } else {
    appendCString(unit.info, directory);
  }
  if (options.indexedName) {
    append<uint8_t>(unit.info, 1);
  } else {
    appendCString(unit.info, name);
  }
  if (options.includeBase) {
    appendULEB(unit.abbrev, DW_AT_str_offsets_base);
    appendULEB(unit.abbrev, DW_FORM_sec_offset);
    append<uint32_t>(unit.info, 8);
  }
  appendULEB(unit.abbrev, 0);
  appendULEB(unit.abbrev, 0);
  appendULEB(unit.abbrev, 0);
  overwrite<uint32_t>(
      unit.info, 0, static_cast<uint32_t>(unit.info.size() - sizeof(uint32_t)));
  return unit;
}

// A relocatable ELF file holding @sections, with this binary's ELF header.
std::vector<uint8_t> elfWithSections(
    std::initializer_list<std::pair<std::string_view, std::span<const uint8_t>>>
        sections) {
  const size_t sectionCount = sections.size() + 2; // null and .shstrtab
  auto header = ElfFile("/proc/self/exe").elfHeader();
  header.e_type = ET_REL;
  header.e_phoff = 0;
  header.e_phnum = 0;
  header.e_phentsize = 0;
  header.e_shoff = sizeof(ElfEhdr);
  header.e_shentsize = sizeof(ElfShdr);
  header.e_shnum = folly::to_narrow(sectionCount);
  header.e_shstrndx = 1;

  std::vector<ElfShdr> shdrs(sectionCount);
  std::vector<uint8_t> bytes(sizeof(ElfEhdr) + sectionCount * sizeof(ElfShdr));
  std::string names(1, '\0');
  shdrs[1].sh_type = SHT_STRTAB;
  shdrs[1].sh_name = folly::to_narrow(names.size());
  names.append(".shstrtab");
  names.push_back('\0');
  size_t index = 2;
  for (const auto& [name, body] : sections) {
    auto& shdr = shdrs[index++];
    shdr.sh_type = SHT_PROGBITS;
    shdr.sh_name = folly::to_narrow(names.size());
    names.append(name);
    names.push_back('\0');
    shdr.sh_offset = bytes.size();
    shdr.sh_size = body.size();
    bytes.insert(bytes.end(), body.begin(), body.end());
  }
  shdrs[1].sh_offset = bytes.size();
  shdrs[1].sh_size = names.size();
  bytes.insert(bytes.end(), names.begin(), names.end());

  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(
      bytes.data() + sizeof(ElfEhdr),
      shdrs.data(),
      sectionCount * sizeof(ElfShdr));
  return bytes;
}

// Serves one file, by path.
class SingleFileElfCache : public ElfCacheBase {
 public:
  SingleFileElfCache(std::string path, std::shared_ptr<ElfFile> file)
      : path_(std::move(path)), file_(std::move(file)) {}

  std::shared_ptr<ElfFile> getFile(std::string_view path) override {
    return path == path_ ? file_ : nullptr;
  }

 private:
  std::string path_;
  std::shared_ptr<ElfFile> file_;
};

class RecordingElfCache : public ElfCacheBase {
 public:
  std::vector<std::string> paths;

  std::shared_ptr<ElfFile> getFile(std::string_view path) override {
    paths.emplace_back(path.data(), path.size());
    return nullptr;
  }
};

TEST(DwarfUtil, NullElfKeepsFindAddressSafe) {
  Dwarf dwarf(nullptr, nullptr);
  SymbolizedFrame frame;
  EXPECT_FALSE(dwarf.findAddress(
      0, LocationInfoMode::FULL, frame, {}, [](std::string_view) {}));
}

TEST(DwarfUtil, SplitDwarfWithoutCacheKeepsMainUnit) {
  const auto unit = splitUnit("/build", "unit.dwo");
  const auto result = getCompilationUnits(nullptr, unit.sections(), 0, true);

  EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
  EXPECT_EQ(uint64_t{0x1234}, result.mainCompilationUnit.dwoId);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, ResolvesLoclistxInSplitUnit) {
  // A DWARF 5 split unit's location list offsets follow the header of its
  // .debug_loclists.dwo contribution; no attribute gives the base.
  const auto info = splitUnit(5, 0x1234); // the DWO ID splitUnit's skeleton has
  const auto abbrev = splitUnitAbbreviation(5);
  const std::vector<uint8_t> line{0};
  const std::vector<uint8_t> strings{'x', 0};
  std::vector<uint8_t> loclists;
  append<uint32_t>(loclists, 0); // length is filled in below
  append<uint16_t>(loclists, 5);
  append<uint8_t>(loclists, sizeof(uintptr_t));
  append<uint8_t>(loclists, 0); // segment selector size
  append<uint32_t>(loclists, 1); // offset count
  append<uint32_t>(loclists, 4); // list 0, relative to the first offset
  loclists.push_back(0); // end of list
  overwrite<uint32_t>(loclists, 0, folly::to_narrow(loclists.size() - 4));
  const auto dwo = elfWithSections({
      {".debug_info.dwo", info},
      {".debug_abbrev.dwo", abbrev},
      {".debug_line.dwo", line},
      {".debug_str.dwo", strings},
      {".debug_loclists.dwo", loclists},
  });
  folly::test::TemporaryFile dwoFile;
  folly::writeFull(dwoFile.fd(), dwo.data(), dwo.size());
  SingleFileElfCache cache(
      "/build/unit.dwo", std::make_shared<ElfFile>(dwoFile.path().c_str()));
  const auto unit = splitUnit("/build", "unit.dwo");

  const auto result = getCompilationUnits(&cache, unit.sections(), 0, true);

  ASSERT_TRUE(result.splitCU.has_value());
  const std::vector<uint8_t> index{0};
  DwarfCursor cursor(index);
  auto location = readAttribute(
      *result.splitCU,
      Die{},
      AttributeSpec{.name = DW_AT_location, .form = DW_FORM_loclistx},
      cursor);
  ASSERT_TRUE(location.hasValue());
  EXPECT_EQ(uint64_t{12 + 4}, std::get<uint64_t>(location->attrValue));
}

TEST(DwarfUtil, SplitDwarfWithoutMainElfSkipsDwpFallback) {
  const auto unit = splitUnit("/build", "unit.dwo");
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(), 0, true);

  const std::vector<std::string> expected{"/build/unit.dwo"};
  EXPECT_EQ(expected, cache.paths);
  EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfEmptyNameSkipsFileLookup) {
  ElfFile elf("/proc/self/exe");
  const auto unit = splitUnit("/build", "");
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(&elf), 0, true);

  EXPECT_TRUE(cache.paths.empty());
  EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfMissingStringBaseSkipsFileLookup) {
  ElfFile elf("/proc/self/exe");
  const auto unit = splitUnit(
      "/build", "unit.dwo", {.indexedDirectory = true, .indexedName = true});
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(&elf), 0, true);

  EXPECT_TRUE(cache.paths.empty());
  EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfResolvesPathsBeforeStringBase) {
  ElfFile elf("/proc/self/exe");
  const auto unit = splitUnit(
      "/build",
      "unit.dwo",
      {.indexedDirectory = true, .indexedName = true, .includeBase = true});
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(&elf), 0, true);

  const std::vector<std::string> expected{
      "/build/unit.dwo",
      std::string(elf.filepath()) + ".dwp",
  };
  EXPECT_EQ(expected, cache.paths);
  EXPECT_EQ("/build", result.mainCompilationUnit.compDir);
  ASSERT_TRUE(result.mainCompilationUnit.dwoName.has_value());
  EXPECT_EQ("unit.dwo", *result.mainCompilationUnit.dwoName);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfEmptyDirectoryIsSafe) {
  const auto unit = splitUnit(
      "",
      "unit.dwo",
      {.indexedDirectory = true, .indexedName = true, .includeBase = true});
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(), 0, true);

  const std::vector<std::string> expected{"/unit.dwo"};
  EXPECT_EQ(expected, cache.paths);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfUnresolvedIndexedDirectorySkipsFileLookup) {
  const auto unit = splitUnit("/build", "unit.dwo", {.indexedDirectory = true});
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(), 0, true);

  EXPECT_TRUE(cache.paths.empty());
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfPathSizeBoundary) {
  struct TestCase {
    size_t directorySize;
    size_t nameSize;
    bool accepted;
  };
  constexpr TestCase kCases[] = {
      {4093, 1, true},
      {4094, 1, false},
      {1, 4093, true},
      {1, 4094, false},
  };
  for (const auto& test : kCases) {
    SCOPED_TRACE(test.directorySize);
    SCOPED_TRACE(test.nameSize);
    const std::string directory(test.directorySize, 'd');
    const std::string name(test.nameSize, 'n');
    const auto unit = splitUnit(directory, name);
    RecordingElfCache cache;
    const auto result = getCompilationUnits(&cache, unit.sections(), 0, true);

    std::vector<std::string> expected;
    if (test.accepted) {
      expected.push_back(directory + "/" + name);
    }
    EXPECT_EQ(expected, cache.paths);
    EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
    EXPECT_FALSE(result.splitCU.has_value());
  }
}

TEST(DwarfUtil, SplitDwarfRejectsOversizedPath) {
  const auto unit = splitUnit(std::string(4096, 'x'), "unit.dwo");
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(), 0, true);

  EXPECT_TRUE(cache.paths.empty());
  EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfAllowsDotDotName) {
  // dwo_name is the compiler's output path relative to comp_dir, so ".."
  // segments are legitimate (e.g. "../obj/a.dwo" for "-o ../obj/a.o").
  const auto unit = splitUnit("/build", "../escape.dwo");
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(), 0, true);

  const std::vector<std::string> expected{"/build/../escape.dwo"};
  EXPECT_EQ(expected, cache.paths);
  EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfAllowsDotDotDirectory) {
  const auto unit = splitUnit("/build/../escape", "unit.dwo");
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(), 0, true);

  const std::vector<std::string> expected{"/build/../escape/unit.dwo"};
  EXPECT_EQ(expected, cache.paths);
  EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, SplitDwarfAllowsDotDotIndexedName) {
  ElfFile elf("/proc/self/exe");
  const auto unit = splitUnit(
      "/build",
      "../escape.dwo",
      {.indexedDirectory = true, .indexedName = true, .includeBase = true});
  RecordingElfCache cache;
  const auto result = getCompilationUnits(&cache, unit.sections(&elf), 0, true);

  const std::vector<std::string> expected{
      "/build/../escape.dwo",
      std::string(elf.filepath()) + ".dwp",
  };
  EXPECT_EQ(expected, cache.paths);
  EXPECT_EQ(unit.info.size(), result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

std::vector<uint8_t> unitAbbreviations(uint64_t cuHighPcForm = DW_FORM_addr) {
  std::vector<uint8_t> bytes;
  appendAbbreviation(
      bytes,
      kCompileUnitCode,
      DW_TAG_compile_unit,
      true,
      {
          {DW_AT_stmt_list, DW_FORM_sec_offset},
          {DW_AT_comp_dir, DW_FORM_string},
          {DW_AT_name, DW_FORM_string},
          {DW_AT_low_pc, DW_FORM_addr},
          {DW_AT_high_pc, cuHighPcForm},
      });
  appendAbbreviation(
      bytes,
      kSubprogramCode,
      DW_TAG_subprogram,
      true,
      {
          {DW_AT_low_pc, DW_FORM_addr},
          {DW_AT_high_pc, DW_FORM_addr},
          {DW_AT_name, DW_FORM_string},
      });
  appendAbbreviation(
      bytes,
      kInlinedSubroutineCode,
      DW_TAG_inlined_subroutine,
      true,
      {
          {DW_AT_low_pc, DW_FORM_addr},
          {DW_AT_high_pc, DW_FORM_addr},
          {DW_AT_abstract_origin, DW_FORM_ref4},
          {DW_AT_call_file, DW_FORM_data1},
          {DW_AT_call_line, DW_FORM_data2},
      });
  appendAbbreviation(bytes, kLexicalBlockCode, DW_TAG_lexical_block, true, {});
  appendAbbreviation(
      bytes,
      kAbstractSubprogramCode,
      DW_TAG_subprogram,
      false,
      {{DW_AT_name, DW_FORM_string}});
  appendULEB(bytes, 0); // end of the abbreviation table
  return bytes;
}

// Line table header shared by the tests below. The entry for
// DW_LNS_fixed_advance_pc claims one LEB operand although the opcode takes a
// fixed uint16_t operand; step() and nextDefineFile() must both special-case
// it rather than trust the table.
void appendUnitLineTableHeader(std::vector<uint8_t>& header) {
  append<uint8_t>(header, 1); // minimum instruction length
  append<uint8_t>(header, 1); // maximum operations per instruction
  append<uint8_t>(header, 1); // default is_stmt
  append<int8_t>(header, -5); // line base
  append<uint8_t>(header, 14); // line range
  append<uint8_t>(header, 13); // opcode base
  constexpr uint8_t kStandardOpcodeLengths[] = {
      0,
      1,
      1,
      1,
      1,
      0,
      0,
      0,
      1,
      0,
      0,
      1,
  };
  header.insert(
      header.end(),
      std::begin(kStandardOpcodeLengths),
      std::end(kStandardOpcodeLengths));
  appendCString(header, "src");
  appendCString(header, "");
  appendCString(header, "main.cpp");
  appendULEB(header, 1); // directory index
  appendULEB(header, 0); // modified time
  appendULEB(header, 0); // file size
  appendCString(header, "");
}

std::vector<uint8_t> finishLineTable(
    const std::vector<uint8_t>& header, const std::vector<uint8_t>& program) {
  std::vector<uint8_t> payload;
  append<uint16_t>(payload, 4); // version
  append<uint32_t>(payload, static_cast<uint32_t>(header.size()));
  payload.insert(payload.end(), header.begin(), header.end());
  payload.insert(payload.end(), program.begin(), program.end());

  std::vector<uint8_t> table;
  append<uint32_t>(table, static_cast<uint32_t>(payload.size()));
  table.insert(table.end(), payload.begin(), payload.end());
  return table;
}

// One sequence mapping [kUnitLowPc, kUnitHighPc) to src/main.cpp line 1.
std::vector<uint8_t> unitLineTable() {
  std::vector<uint8_t> header;
  appendUnitLineTableHeader(header);

  std::vector<uint8_t> program;
  program.push_back(0);
  appendULEB(program, sizeof(uintptr_t) + 1);
  program.push_back(DW_LNE_set_address);
  append<uintptr_t>(program, kUnitLowPc);
  program.push_back(DW_LNS_set_file);
  appendULEB(program, 1);
  program.push_back(DW_LNS_copy);
  program.push_back(DW_LNS_advance_pc);
  appendULEB(program, kUnitHighPc - kUnitLowPc);
  program.push_back(0);
  appendULEB(program, 1);
  program.push_back(DW_LNE_end_sequence);

  return finishLineTable(header, program);
}

// One sequence committing file index 2 (past the initial table) before a
// DW_LNS_fixed_advance_pc and a DW_LNE_define_file for extra.cpp.
std::vector<uint8_t> defineFileLineTable() {
  std::vector<uint8_t> header;
  appendUnitLineTableHeader(header);

  std::vector<uint8_t> defineFile;
  defineFile.push_back(DW_LNE_define_file);
  appendCString(defineFile, "extra.cpp");
  appendULEB(defineFile, 0); // directory index
  appendULEB(defineFile, 0); // modified time
  appendULEB(defineFile, 0); // file size

  std::vector<uint8_t> program;
  program.push_back(0);
  appendULEB(program, sizeof(uintptr_t) + 1);
  program.push_back(DW_LNE_set_address);
  append<uintptr_t>(program, kUnitLowPc);
  program.push_back(DW_LNS_set_file);
  appendULEB(program, 2);
  program.push_back(DW_LNS_copy);
  program.push_back(DW_LNS_fixed_advance_pc);
  append<uint16_t>(program, 1);
  program.push_back(0);
  appendULEB(program, defineFile.size());
  program.insert(program.end(), defineFile.begin(), defineFile.end());
  program.push_back(DW_LNS_advance_pc);
  appendULEB(program, kUnitHighPc - kUnitLowPc);
  program.push_back(0);
  appendULEB(program, 1);
  program.push_back(DW_LNE_end_sequence);

  return finishLineTable(header, program);
}

void appendCompileUnitDie(std::vector<uint8_t>& info) {
  appendULEB(info, kCompileUnitCode);
  append<uint32_t>(info, 0); // DW_AT_stmt_list
  appendCString(info, "/build");
  appendCString(info, "main.cpp");
  append<uintptr_t>(info, kUnitLowPc);
  append<uintptr_t>(info, kUnitHighPc);
}

void appendCompileUnitDieWithOffsetHighPc(
    std::vector<uint8_t>& info, uint64_t highPcOffset) {
  appendULEB(info, kCompileUnitCode);
  append<uint32_t>(info, 0); // DW_AT_stmt_list
  appendCString(info, "/build");
  appendCString(info, "main.cpp");
  append<uintptr_t>(info, kUnitLowPc);
  appendULEB(info, highPcOffset);
}

// Returns the offset to use as DW_AT_abstract_origin.
size_t appendAbstractSubprogramDie(
    std::vector<uint8_t>& info, const char* name) {
  const auto offset = info.size();
  appendULEB(info, kAbstractSubprogramCode);
  appendCString(info, name);
  return offset;
}

void appendSubprogramDie(std::vector<uint8_t>& info) {
  appendULEB(info, kSubprogramCode);
  append<uintptr_t>(info, kUnitLowPc);
  append<uintptr_t>(info, kUnitHighPc);
  appendCString(info, "caller");
}

std::vector<uint8_t> indexedHighPcAbbreviations() {
  std::vector<uint8_t> bytes;
  appendAbbreviation(
      bytes,
      kCompileUnitCode,
      DW_TAG_compile_unit,
      true,
      {
          {DW_AT_stmt_list, DW_FORM_sec_offset},
          {DW_AT_comp_dir, DW_FORM_string},
          {DW_AT_name, DW_FORM_string},
          {DW_AT_low_pc, DW_FORM_addr},
          {DW_AT_high_pc, DW_FORM_addr},
      });
  appendAbbreviation(
      bytes,
      kSubprogramCode,
      DW_TAG_subprogram,
      false,
      {
          {DW_AT_low_pc, DW_FORM_addr},
          {DW_AT_high_pc, DW_FORM_GNU_addr_index},
          {DW_AT_name, DW_FORM_string},
      });
  appendULEB(bytes, 0); // end of the abbreviation table
  return bytes;
}

void appendIndexedHighPcSubprogramDie(
    std::vector<uint8_t>& info, uint64_t index) {
  appendULEB(info, kSubprogramCode);
  append<uintptr_t>(info, kUnitLowPc);
  appendULEB(info, index);
  appendCString(info, "indexed");
}

void appendInlinedSubroutineDie(
    std::vector<uint8_t>& info, size_t abstractOrigin, uint16_t callLine) {
  appendULEB(info, kInlinedSubroutineCode);
  append<uintptr_t>(info, kUnitLowPc);
  append<uintptr_t>(info, kUnitHighPc);
  append<uint32_t>(info, static_cast<uint32_t>(abstractOrigin));
  append<uint8_t>(info, 1); // DW_AT_call_file
  append<uint16_t>(info, callLine);
}

void appendLexicalBlockDie(std::vector<uint8_t>& info) {
  appendULEB(info, kLexicalBlockCode);
}

void appendChildrenTerminator(std::vector<uint8_t>& info) {
  info.push_back(0);
}

void ignoreParameterName(std::string_view) {}

struct InlineUnit {
  std::vector<uint8_t> info;
  std::vector<uint8_t> abbrev = unitAbbreviations();
  std::vector<uint8_t> line = unitLineTable();

  // The sections are not owned by the returned units, so this object has to
  // outlive them.
  CompilationUnits units() const {
    CompilationUnits result{};
    auto& cu = result.mainCompilationUnit;
    cu.version = 4;
    cu.addrSize = sizeof(uintptr_t);
    cu.size = static_cast<uint32_t>(info.size());
    cu.firstDie = 0;
    cu.abbrevOffset = 0;
    cu.debugSections.debugInfo = info;
    cu.debugSections.debugAbbrev = abbrev;
    cu.debugSections.debugLine = line;
    return result;
  }
};

TEST(DwarfImpl, FindsInlinedCallSite) {
  InlineUnit unit;
  appendCompileUnitDie(unit.info);
  const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
  appendSubprogramDie(unit.info);
  appendInlinedSubroutineDie(unit.info, origin, 100);
  appendChildrenTerminator(unit.info); // inlined subroutine
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, 2> inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, inlineFrames, ignoreParameterName));

  EXPECT_STREQ("caller", frame.name);
  EXPECT_TRUE(frame.location.hasFileAndLine);
  EXPECT_EQ("main.cpp", frame.location.file.file());
  EXPECT_EQ(100, frame.location.line); // the call site of the inlined frame
  ASSERT_TRUE(inlineFrames[0].found);
  EXPECT_STREQ("inlinee", inlineFrames[0].name);
  EXPECT_EQ(kLineFromLineProgram, inlineFrames[0].location.line);
  EXPECT_FALSE(inlineFrames[1].found);
}

TEST(DwarfImpl, DecodesDuplicateAbbreviationCodeByItsFirstDefinition) {
  InlineUnit unit;
  unit.abbrev.pop_back(); // the abbreviation table terminator
  appendAbbreviation(
      unit.abbrev, kSubprogramCode, DW_TAG_lexical_block, false, {});
  appendULEB(unit.abbrev, 0); // end of the abbreviation table
  appendCompileUnitDie(unit.info);
  appendSubprogramDie(unit.info);
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL);
  SymbolizedFrame frame;

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, std::span<SymbolizedFrame>{}, ignoreParameterName));

  EXPECT_STREQ("caller", frame.name);
}

TEST(DwarfImpl, SkipsNullDieWithPaddedCode) {
  // A ULEB128 code may be padded; 0x80 0x00 encodes the null DIE in two bytes.
  InlineUnit unit;
  appendCompileUnitDie(unit.info);
  appendLexicalBlockDie(unit.info);
  unit.info.insert(unit.info.end(), {0x80, 0x00}); // lexical block children
  appendSubprogramDie(unit.info);
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL);
  SymbolizedFrame frame;

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, std::span<SymbolizedFrame>{}, ignoreParameterName));

  EXPECT_STREQ("caller", frame.name);
}

TEST(DwarfImpl, FindsInlinedCallSiteInWithStatement) {
  constexpr uint64_t kWithStmtCode = 6;
  InlineUnit unit;
  unit.abbrev.pop_back(); // the abbreviation table terminator
  appendAbbreviation(unit.abbrev, kWithStmtCode, DW_TAG_with_stmt, true, {});
  appendULEB(unit.abbrev, 0); // end of the abbreviation table
  appendCompileUnitDie(unit.info);
  const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
  appendSubprogramDie(unit.info);
  appendULEB(unit.info, kWithStmtCode);
  appendInlinedSubroutineDie(unit.info, origin, 100);
  appendChildrenTerminator(unit.info); // inlined subroutine
  appendChildrenTerminator(unit.info); // with statement
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, 2> inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, inlineFrames, ignoreParameterName));

  EXPECT_EQ(100, frame.location.line);
  ASSERT_TRUE(inlineFrames[0].found);
  EXPECT_STREQ("inlinee", inlineFrames[0].name);
}

TEST(DwarfImpl, RejectsOverflowingAbstractOriginOffset) {
  constexpr uint64_t kRef8InlinedCode = 6;
  constexpr size_t kUnitOffset = 0x100;
  InlineUnit unit;
  unit.abbrev.pop_back(); // the abbreviation table terminator
  appendAbbreviation(
      unit.abbrev,
      kRef8InlinedCode,
      DW_TAG_inlined_subroutine,
      false,
      {
          {DW_AT_low_pc, DW_FORM_addr},
          {DW_AT_high_pc, DW_FORM_addr},
          {DW_AT_abstract_origin, DW_FORM_ref8},
          {DW_AT_call_file, DW_FORM_data1},
          {DW_AT_call_line, DW_FORM_data2},
      });
  appendULEB(unit.abbrev, 0);

  unit.info.resize(kUnitOffset, 0);
  appendCompileUnitDie(unit.info);
  appendAbstractSubprogramDie(unit.info, "inlinee");
  appendSubprogramDie(unit.info);
  appendULEB(unit.info, kRef8InlinedCode);
  append<uintptr_t>(unit.info, kUnitLowPc);
  append<uintptr_t>(unit.info, kUnitHighPc);
  append<uint64_t>(unit.info, std::numeric_limits<uint64_t>::max());
  append<uint8_t>(unit.info, 1); // DW_AT_call_file
  append<uint16_t>(unit.info, 100); // DW_AT_call_line
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit

  auto units = unit.units();
  auto& cu = units.mainCompilationUnit;
  cu.offset = kUnitOffset;
  cu.firstDie = kUnitOffset;
  cu.size = static_cast<uint32_t>(unit.info.size() - kUnitOffset);
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, 2> inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, inlineFrames, ignoreParameterName));

  EXPECT_FALSE(inlineFrames[0].found);
}

TEST(DwarfImpl, RejectsNonReferenceAbstractOriginForm) {
  constexpr uint64_t kBadInlinedCode = 6;
  constexpr uint64_t kBadForms[] = {
      DW_FORM_data4,
      DW_FORM_ref_sig8,
      DW_FORM_sec_offset,
      DW_FORM_flag_present,
  };
  for (const auto form : kBadForms) {
    SCOPED_TRACE(form);
    InlineUnit unit;
    unit.abbrev.pop_back(); // the abbreviation table terminator
    appendAbbreviation(
        unit.abbrev,
        kBadInlinedCode,
        DW_TAG_inlined_subroutine,
        false,
        {
            {DW_AT_low_pc, DW_FORM_addr},
            {DW_AT_high_pc, DW_FORM_addr},
            {DW_AT_abstract_origin, form},
            {DW_AT_call_file, DW_FORM_data1},
            {DW_AT_call_line, DW_FORM_data2},
        });
    appendULEB(unit.abbrev, 0);

    appendCompileUnitDie(unit.info);
    const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
    appendSubprogramDie(unit.info);
    appendULEB(unit.info, kBadInlinedCode);
    append<uintptr_t>(unit.info, kUnitLowPc);
    append<uintptr_t>(unit.info, kUnitHighPc);
    if (form == DW_FORM_data4 || form == DW_FORM_sec_offset) {
      append<uint32_t>(unit.info, static_cast<uint32_t>(origin));
    } else if (form == DW_FORM_ref_sig8) {
      append<uint64_t>(unit.info, origin);
    }
    append<uint8_t>(unit.info, 1); // DW_AT_call_file
    append<uint16_t>(unit.info, 100); // DW_AT_call_line
    appendChildrenTerminator(unit.info); // subprogram
    appendChildrenTerminator(unit.info); // compile unit

    auto units = unit.units();
    DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
    SymbolizedFrame frame;
    std::array<SymbolizedFrame, 2> inlineFrames{};

    ASSERT_TRUE(dwarf.findLocation(
        kUnitAddress, frame, inlineFrames, ignoreParameterName));

    EXPECT_FALSE(inlineFrames[0].found);
  }
}

TEST(DwarfImpl, KeepsInlineFrameWithMalformedTrailingSibling) {
  InlineUnit unit;
  appendCompileUnitDie(unit.info);
  const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
  appendSubprogramDie(unit.info);
  appendInlinedSubroutineDie(unit.info, origin, 100);
  appendChildrenTerminator(unit.info); // inlined subroutine
  appendULEB(unit.info, 127); // unknown abbreviation on a trailing sibling
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, 2> inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(kUnitAddress, frame, inlineFrames, {}));

  EXPECT_STREQ("caller", frame.name);
  EXPECT_TRUE(frame.location.hasFileAndLine);
  EXPECT_EQ("main.cpp", frame.location.file.file());
  EXPECT_EQ(100, frame.location.line);
  ASSERT_TRUE(inlineFrames[0].found);
  EXPECT_STREQ("inlinee", inlineFrames[0].name);
  EXPECT_EQ(kLineFromLineProgram, inlineFrames[0].location.line);
  EXPECT_FALSE(inlineFrames[1].found);
}

TEST(DwarfImpl, KeepsInlineFrameWhenIncompleteMatchStopsRootSearch) {
  InlineUnit unit;
  appendCompileUnitDie(unit.info);
  const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
  appendSubprogramDie(unit.info);
  appendLexicalBlockDie(unit.info);
  appendInlinedSubroutineDie(unit.info, origin, 100);
  appendChildrenTerminator(unit.info); // inlined subroutine
  appendChildrenTerminator(unit.info); // lexical block
  appendSubprogramDie(unit.info); // matching child without inline call info
  appendChildrenTerminator(unit.info); // matching child
  appendULEB(unit.info, 127); // unknown abbreviation on a trailing sibling
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, 2> inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(kUnitAddress, frame, inlineFrames, {}));

  EXPECT_STREQ("caller", frame.name);
  EXPECT_TRUE(frame.location.hasFileAndLine);
  EXPECT_EQ("main.cpp", frame.location.file.file());
  EXPECT_EQ(100, frame.location.line);
  ASSERT_TRUE(inlineFrames[0].found);
  EXPECT_STREQ("inlinee", inlineFrames[0].name);
  EXPECT_EQ(kLineFromLineProgram, inlineFrames[0].location.line);
  EXPECT_FALSE(inlineFrames[1].found);
}

TEST(DwarfImpl, ReportsAtMostMaxInlineFramesWithLargerBuffer) {
  // More nested inlined subroutines than are reported, and a buffer with room
  // for more. Only the outermost kMaxInlineLocationInfoPerFrame frames are
  // known to be correct: the search stops one call location later, so the
  // line table's line belongs to an inlinee deeper than any it found.
  constexpr size_t kNested = kMaxInlineLocationInfoPerFrame + 2;
  InlineUnit unit;
  appendCompileUnitDie(unit.info);
  const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
  appendSubprogramDie(unit.info);
  for (size_t i = 0; i < kNested; ++i) {
    appendInlinedSubroutineDie(
        unit.info, origin, static_cast<uint16_t>(100 + i));
  }
  for (size_t i = 0; i < kNested; ++i) {
    appendChildrenTerminator(unit.info); // nested inlined subroutine
  }
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, kMaxInlineLocationInfoPerFrame + 4>
      inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, inlineFrames, ignoreParameterName));

  EXPECT_EQ(100, frame.location.line);
  ASSERT_TRUE(inlineFrames[kMaxInlineLocationInfoPerFrame - 1].found);
  EXPECT_FALSE(inlineFrames[kMaxInlineLocationInfoPerFrame].found);
  EXPECT_EQ(
      100 + kMaxInlineLocationInfoPerFrame, inlineFrames[0].location.line);
}

TEST(DwarfImpl, StopsInlineSearchWhenCallLocationsAreFull) {
  // A lexical block whose nested inlined subroutines fill the call location
  // buffer, followed by a sibling that also contains the address. The sibling
  // must not be recorded past the end of the buffer; the recorded frames are
  // the innermost ones from the nested chain.
  //
  // The stray write this guards against is invisible to the expectations
  // below: the extra entry falls outside the window fillInlineFrames keeps,
  // so only ASAN (stack-buffer-overflow) catches it. This relies on
  // inlineFrames having exactly kMaxInlineLocationInfoPerFrame entries, which
  // makes the call-location buffer exactly fill the stack array.
  constexpr size_t kNested = kMaxInlineLocationInfoPerFrame + 1;
  InlineUnit unit;
  appendCompileUnitDie(unit.info);
  const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
  appendSubprogramDie(unit.info);
  appendLexicalBlockDie(unit.info);
  for (size_t i = 0; i < kNested; ++i) {
    appendInlinedSubroutineDie(
        unit.info, origin, static_cast<uint16_t>(100 + i));
  }
  for (size_t i = 0; i < kNested; ++i) {
    appendChildrenTerminator(unit.info); // nested inlined subroutine
  }
  appendChildrenTerminator(unit.info); // lexical block
  appendInlinedSubroutineDie(unit.info, origin, 999);
  appendChildrenTerminator(unit.info); // sibling inlined subroutine
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, kMaxInlineLocationInfoPerFrame> inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, inlineFrames, ignoreParameterName));

  EXPECT_EQ(100, frame.location.line);
  ASSERT_TRUE(inlineFrames.front().found);
  ASSERT_TRUE(inlineFrames.back().found);
  EXPECT_EQ(100 + kNested - 1, inlineFrames.front().location.line);
  EXPECT_EQ(101, inlineFrames.back().location.line);
  for (const auto& inlineFrame : inlineFrames) {
    EXPECT_NE(999, inlineFrame.location.line);
  }
}

TEST(DwarfImpl, WalksDeeplyNestedDiesWithoutRecursion) {
  // Nesting depth is bounded only by the size of the unit, so the searches
  // must not use one call frame per level.
  constexpr size_t kDepth = 50000;
  InlineUnit unit;
  appendCompileUnitDie(unit.info);
  const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
  // A deep subtree without a subprogram, walked while looking for the
  // subprogram that contains the address.
  for (size_t i = 0; i < kDepth; ++i) {
    appendLexicalBlockDie(unit.info);
  }
  for (size_t i = 0; i < kDepth; ++i) {
    appendChildrenTerminator(unit.info);
  }
  // A deeply nested inlined call, walked while looking for inline frames.
  appendSubprogramDie(unit.info);
  for (size_t i = 0; i < kDepth; ++i) {
    appendLexicalBlockDie(unit.info);
  }
  appendInlinedSubroutineDie(unit.info, origin, 100);
  appendChildrenTerminator(unit.info); // inlined subroutine
  for (size_t i = 0; i < kDepth; ++i) {
    appendChildrenTerminator(unit.info);
  }
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, 2> inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, inlineFrames, ignoreParameterName));

  EXPECT_STREQ("caller", frame.name);
  EXPECT_EQ(100, frame.location.line);
  ASSERT_TRUE(inlineFrames[0].found);
  EXPECT_STREQ("inlinee", inlineFrames[0].name);
  EXPECT_EQ(kLineFromLineProgram, inlineFrames[0].location.line);
}

TEST(DwarfImpl, ReportsLineWhenChildrenTerminatorIsMissing) {
  // The inlined subroutine, the subprogram and the compile unit all declare
  // children, but the unit ends before their terminators.
  InlineUnit unit;
  appendCompileUnitDie(unit.info);
  const auto origin = appendAbstractSubprogramDie(unit.info, "inlinee");
  appendSubprogramDie(unit.info);
  appendInlinedSubroutineDie(unit.info, origin, 100);
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL_WITH_INLINE);
  SymbolizedFrame frame;
  std::array<SymbolizedFrame, 2> inlineFrames{};

  ASSERT_TRUE(dwarf.findLocation(kUnitAddress, frame, inlineFrames, {}));

  EXPECT_TRUE(frame.location.hasFileAndLine);
  EXPECT_EQ("main.cpp", frame.location.file.file());
  EXPECT_EQ(kLineFromLineProgram, frame.location.line);
  EXPECT_FALSE(inlineFrames[0].found);
}

TEST(DwarfLineNumberVM, FindsDefineFileAfterFixedAdvancePc) {
  const auto table = defineFileLineTable();
  DebugSections sections{};
  DwarfLineNumberVM vm(table, "", sections);
  Path file;
  uint64_t line = 0;

  ASSERT_TRUE(vm.findAddress(kUnitLowPc, file, line));

  EXPECT_EQ("extra.cpp", file.file());
  EXPECT_EQ(1, line);
}

TEST(DwarfImpl, TreatsOffsetHighPcAsLowPcRelative) {
  // The compilation unit range is [kUnitLowPc, kUnitLowPc + 0x100): the query
  // address is covered by the compilation unit, the line program, and the
  // subprogram. Reading the offset high_pc as an absolute address would
  // reject the unit because the query address is above the raw offset value.
  InlineUnit unit;
  unit.abbrev = unitAbbreviations(DW_FORM_udata);
  appendCompileUnitDieWithOffsetHighPc(unit.info, 0x100);
  appendSubprogramDie(unit.info);
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  auto units = unit.units();
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL);
  SymbolizedFrame frame;

  ASSERT_TRUE(dwarf.findLocation(
      kUnitLowPc + 0x50,
      frame,
      std::span<SymbolizedFrame>{},
      ignoreParameterName));

  EXPECT_STREQ("caller", frame.name);
  EXPECT_TRUE(frame.location.hasFileAndLine);
}

TEST(DwarfImpl, ChecksRangesOfCompilationUnitWithoutLowPc) {
  // DW_AT_low_pc is optional beside DW_AT_ranges; without it the list holds
  // absolute addresses.
  InlineUnit unit;
  unit.abbrev.clear();
  appendAbbreviation(
      unit.abbrev,
      kCompileUnitCode,
      DW_TAG_compile_unit,
      true,
      {
          {DW_AT_stmt_list, DW_FORM_sec_offset},
          {DW_AT_comp_dir, DW_FORM_string},
          {DW_AT_name, DW_FORM_string},
          {DW_AT_ranges, DW_FORM_sec_offset},
      });
  appendAbbreviation(
      unit.abbrev,
      kSubprogramCode,
      DW_TAG_subprogram,
      true,
      {
          {DW_AT_low_pc, DW_FORM_addr},
          {DW_AT_high_pc, DW_FORM_addr},
          {DW_AT_name, DW_FORM_string},
      });
  appendULEB(unit.abbrev, 0); // end of the abbreviation table
  appendULEB(unit.info, kCompileUnitCode);
  append<uint32_t>(unit.info, 0); // DW_AT_stmt_list
  appendCString(unit.info, "/build");
  appendCString(unit.info, "main.cpp");
  append<uint32_t>(unit.info, 0); // DW_AT_ranges
  appendSubprogramDie(unit.info);
  appendChildrenTerminator(unit.info); // subprogram
  appendChildrenTerminator(unit.info); // compile unit
  std::vector<uint8_t> ranges;
  append<uint64_t>(ranges, kUnitLowPc);
  append<uint64_t>(ranges, kUnitHighPc);
  append<uint64_t>(ranges, 0); // end of list
  append<uint64_t>(ranges, 0);
  auto units = unit.units();
  units.mainCompilationUnit.debugSections.debugRanges = ranges;
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL);

  SymbolizedFrame frame;
  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, std::span<SymbolizedFrame>{}, ignoreParameterName));
  EXPECT_STREQ("caller", frame.name);
  EXPECT_TRUE(frame.location.hasFileAndLine);

  SymbolizedFrame outside;
  EXPECT_FALSE(dwarf.findLocation(
      kUnitHighPc, outside, std::span<SymbolizedFrame>{}, ignoreParameterName));
}

TEST(DwarfImpl, TreatsGnuAddrIndexHighPcAsAddress) {
  // The address table holds kUnitLowPc at index 0, so the subprogram range is
  // the empty [kUnitLowPc, kUnitLowPc): the query address is covered by the
  // compilation unit and the line program but not by the subprogram. Reading
  // the indexed high_pc as an offset would instead produce
  // [kUnitLowPc, 2 * kUnitLowPc) and match.
  InlineUnit unit;
  unit.abbrev = indexedHighPcAbbreviations();
  appendCompileUnitDie(unit.info);
  appendIndexedHighPcSubprogramDie(unit.info, 0);
  appendChildrenTerminator(unit.info); // compile unit
  std::vector<uint8_t> addresses;
  append<uintptr_t>(addresses, kUnitLowPc);
  auto units = unit.units();
  units.mainCompilationUnit.addrBase = 0;
  units.mainCompilationUnit.debugSections.debugAddr = addresses;
  DwarfImpl dwarf(nullptr, units, LocationInfoMode::FULL);
  SymbolizedFrame frame;

  ASSERT_TRUE(dwarf.findLocation(
      kUnitAddress, frame, std::span<SymbolizedFrame>{}, ignoreParameterName));

  EXPECT_TRUE(frame.location.hasFileAndLine);
  EXPECT_EQ(nullptr, frame.name);
}

TEST(DwarfUtil, FailedMetadataClearsCollectedBases) {
  std::vector<uint8_t> abbrev;
  appendULEB(abbrev, 1);
  appendULEB(abbrev, DW_TAG_compile_unit);
  abbrev.push_back(DW_CHILDREN_no);
  appendULEB(abbrev, DW_AT_GNU_ranges_base);
  appendULEB(abbrev, DW_FORM_sec_offset);
  appendULEB(abbrev, DW_AT_GNU_addr_base);
  appendULEB(abbrev, DW_FORM_sec_offset);
  appendULEB(abbrev, DW_AT_loclists_base);
  appendULEB(abbrev, DW_FORM_sec_offset);
  appendULEB(abbrev, DW_AT_rnglists_base);
  appendULEB(abbrev, DW_FORM_sec_offset);
  appendULEB(abbrev, DW_AT_str_offsets_base);
  appendULEB(abbrev, DW_FORM_sec_offset);
  appendULEB(abbrev, DW_AT_GNU_ranges_base);
  appendULEB(abbrev, DW_FORM_string);
  appendULEB(abbrev, 0);
  appendULEB(abbrev, 0);

  std::vector<uint8_t> info;
  append<uint32_t>(info, 0); // length is filled in below
  append<uint16_t>(info, 4);
  append<uint32_t>(info, 0); // abbreviation offset
  append<uint8_t>(info, sizeof(uintptr_t));
  appendULEB(info, 1);
  append<uint32_t>(info, 0x30); // DW_AT_GNU_ranges_base
  append<uint32_t>(info, 0x40); // DW_AT_GNU_addr_base
  append<uint32_t>(info, 0x50); // DW_AT_loclists_base
  append<uint32_t>(info, 0x60); // DW_AT_rnglists_base
  append<uint32_t>(info, 0x70); // DW_AT_str_offsets_base
  appendCString(info, "build"); // mistyped repeat: fails metadata collection
  overwrite<uint32_t>(
      info, 0, folly::to_narrow(info.size() - sizeof(uint32_t)));

  DebugSections sections{};
  sections.debugInfo = info;
  sections.debugAbbrev = abbrev;
  const auto result = getCompilationUnits(nullptr, sections, 0);

  const auto& mainCU = result.mainCompilationUnit;
  EXPECT_FALSE(mainCU.rangesBase.has_value());
  EXPECT_FALSE(mainCU.addrBase.has_value());
  EXPECT_FALSE(mainCU.loclistsBase.has_value());
  EXPECT_FALSE(mainCU.rnglistsBase.has_value());
  EXPECT_FALSE(mainCU.strOffsetsBase.has_value());
}

TEST(DwarfUtil, ParsesDwarf4CompilationUnitHeader) {
  const auto bytes = dwarf4Header();

  auto result = parseCompilationUnitHeader(bytes, 0);

  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result->is64Bit);
  EXPECT_EQ(bytes.size(), result->size);
  EXPECT_EQ(4, result->version);
  EXPECT_EQ(DW_UT_compile, result->unitType);
  EXPECT_EQ(sizeof(uintptr_t), result->addrSize);
  EXPECT_EQ(uint64_t{0x1234}, result->abbrevOffset);
  EXPECT_EQ(bytes.size(), result->firstDie);
  EXPECT_FALSE(result->dwoId.has_value());
}

TEST(DwarfUtil, ParsesDwarf5ExtendedLengthSkeletonHeader) {
  const auto bytes = dwarf5SkeletonHeader();

  auto result = parseCompilationUnitHeader(bytes, 0);

  ASSERT_TRUE(result.hasValue());
  EXPECT_TRUE(result->is64Bit);
  EXPECT_EQ(bytes.size(), result->size);
  EXPECT_EQ(5, result->version);
  EXPECT_EQ(DW_UT_skeleton, result->unitType);
  EXPECT_EQ(0x123456789abcdef0, result->abbrevOffset);
  ASSERT_TRUE(result->dwoId.has_value());
  EXPECT_EQ(0xfedcba9876543210, *result->dwoId);
}

TEST(DwarfUtil, ParsesUnsupportedDwarf5UnitTypeHeader) {
  // DW_UT_type is valid but unsupported: parsing stops after the unit type.
  auto bytes = dwarf5SkeletonHeader();
  overwrite<uint8_t>(bytes, 14, DW_UT_type);

  auto result = parseCompilationUnitHeader(bytes, 0);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(DW_UT_type, result->unitType);
  EXPECT_EQ(15, result->firstDie);
  EXPECT_FALSE(result->dwoId.has_value());
}

TEST(DwarfUtil, ReportsAbsoluteHeaderOffsets) {
  auto header = dwarf4Header();
  std::vector<uint8_t> bytes{0xaa, 0xbb, 0xcc};
  bytes.insert(bytes.end(), header.begin(), header.end());

  auto result = parseCompilationUnitHeader(bytes, 3);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(bytes.size(), result->firstDie);
}

TEST(DwarfUtil, RejectsEveryTruncatedHeaderPrefix) {
  const auto bytes = dwarf5SkeletonHeader();
  for (size_t size = 0; size < bytes.size(); ++size) {
    SCOPED_TRACE(size);
    auto result = parseCompilationUnitHeader(
        std::span<const uint8_t>{bytes}.first(size), 0);
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
  }
}

TEST(DwarfUtil, RejectsOutOfRangeCompilationUnitOffset) {
  const auto bytes = dwarf4Header();

  auto result = parseCompilationUnitHeader(bytes, bytes.size() + 1);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_offset, result.error().code);
}

TEST(DwarfUtil, GetCompilationUnitsRejectsTruncatedHeader) {
  const std::vector<uint8_t> bytes{0x01, 0x02, 0x03};
  DebugSections sections{};
  sections.debugInfo = bytes;

  auto result = getCompilationUnits(nullptr, sections, 0);

  EXPECT_EQ(uint32_t{0}, result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, RejectsReservedInitialLength) {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, 0xfffffff0);

  auto result = parseCompilationUnitHeader(bytes, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
}

TEST(DwarfUtil, RejectsInvalidCompilationUnitFields) {
  {
    auto bytes = dwarf4Header();
    overwrite<uint16_t>(bytes, sizeof(uint32_t), 1);
    auto result = parseCompilationUnitHeader(bytes, 0);
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
  }
  {
    auto bytes = dwarf4Header();
    overwrite<uint8_t>(bytes, bytes.size() - 1, 3);
    auto result = parseCompilationUnitHeader(bytes, 0);
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
  }
  {
    auto bytes = dwarf5SkeletonHeader();
    overwrite<uint8_t>(bytes, 14, 0xff);
    auto result = parseCompilationUnitHeader(bytes, 0);
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
  }
}

TEST(DwarfUtil, ParsesDwpCompilationUnitContribution) {
  constexpr uint64_t kDwoId = 0x123456789abcdef0;
  const auto bytes = dwpIndex(kDwoId);
  CompilationUnit cu{};

  auto result = findDwpCompilationUnit(bytes, kDwoId, cu);

  ASSERT_TRUE(result.hasValue());
  EXPECT_TRUE(*result);
  EXPECT_EQ(uint32_t{0x10}, cu.offset);
  ASSERT_TRUE(cu.abbrevOffset.has_value());
  EXPECT_EQ(uint64_t{0x20}, *cu.abbrevOffset);
  ASSERT_TRUE(cu.strOffsetsBase.has_value());
  EXPECT_EQ(uint64_t{0x30}, *cu.strOffsetsBase);
  ASSERT_TRUE(cu.rnglistsBase.has_value());
  EXPECT_EQ(uint64_t{0x40}, *cu.rnglistsBase);
}

TEST(DwarfUtil, ParsesDwpLoclistsContributionOnlyFromVersion5Index) {
  // Version 2 indexes give .debug_loc.dwo the id of DWARF 5's loclists.
  constexpr uint64_t kDwoId = 0x123456789abcdef0;
  CompilationUnit v5{};
  CompilationUnit v2{};

  ASSERT_TRUE(*findDwpCompilationUnit(dwpIndex(kDwoId, 1, 5), kDwoId, v5));
  ASSERT_TRUE(*findDwpCompilationUnit(dwpIndex(kDwoId, 1, 2), kDwoId, v2));

  ASSERT_TRUE(v5.loclistsBase.has_value());
  EXPECT_EQ(uint64_t{0x50}, *v5.loclistsBase);
  EXPECT_FALSE(v2.loclistsBase.has_value());
}

TEST(DwarfUtil, MissingDwpCompilationUnitDoesNotModifyOutput) {
  const auto bytes = dwpIndex(0x1234);
  CompilationUnit cu{};
  cu.offset = 0x55;

  auto result = findDwpCompilationUnit(bytes, 0x4321, cu);

  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(*result);
  EXPECT_EQ(uint32_t{0x55}, cu.offset);
}

TEST(DwarfUtil, RejectsEveryTruncatedDwpIndexPrefix) {
  constexpr uint64_t kDwoId = 0x123456789abcdef0;
  const auto bytes = dwpIndex(kDwoId);
  for (size_t size = 1; size < bytes.size(); ++size) {
    SCOPED_TRACE(size);
    CompilationUnit cu{};
    auto result = findDwpCompilationUnit(
        std::span<const uint8_t>{bytes}.first(size), kDwoId, cu);
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
  }
}

TEST(DwarfUtil, RejectsInvalidDwpUnitIndexWithoutModifyingOutput) {
  constexpr uint64_t kDwoId = 0x123456789abcdef0;
  const auto bytes = dwpIndex(kDwoId, 2);
  CompilationUnit cu{};
  cu.offset = 0x55;

  auto result = findDwpCompilationUnit(bytes, kDwoId, cu);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
  EXPECT_EQ(uint32_t{0x55}, cu.offset);
}

TEST(DwarfUtil, RejectsOverflowingDwpDimensions) {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, 2);
  append<uint32_t>(bytes, std::numeric_limits<uint32_t>::max());
  append<uint32_t>(bytes, std::numeric_limits<uint32_t>::max());
  append<uint32_t>(bytes, 0);
  CompilationUnit cu{};

  auto result = findDwpCompilationUnit(bytes, 0x1234, cu);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::integer_overflow, result.error().code);
}

TEST(DwarfUtil, FindsDwpUnitPastTruncatedInfoOffset) {
  if (sizeof(size_t) < sizeof(uint64_t)) {
    GTEST_SKIP() << "requires a 64-bit address space";
  }
  constexpr uint64_t kTruncatedOffset = 0x10;
  constexpr uint64_t kOffset = (uint64_t{1} << 32) + kTruncatedOffset;
  constexpr uint64_t kDwoId = 0x123456789abcdef0;
  SparseSection info(folly::to_narrow(kOffset + 0x1000));
  if (!info.valid()) {
    GTEST_SKIP() << "cannot map a section larger than 4 GiB";
  }
  for (uint16_t version : {4, 5}) {
    SCOPED_TRACE(version);
    const auto abbrev = splitUnitAbbreviation(version);
    info.write(kTruncatedOffset, splitUnit(version, kDwoId + 1));
    info.write(folly::to_narrow(kOffset), splitUnit(version, kDwoId));
    CompilationUnit cu{};
    cu.debugSections.debugInfo = info.bytes();
    cu.debugSections.debugAbbrev = abbrev;
    cu.offset = kTruncatedOffset;

    EXPECT_TRUE(parseDwpCompilationUnit(cu, kDwoId));

    EXPECT_EQ(kOffset, cu.offset);
    ASSERT_TRUE(cu.dwoId.has_value());
    EXPECT_EQ(kDwoId, *cu.dwoId);
  }
}

TEST(DwarfUtil, ParsesDwpUnitNamedThroughStrx) {
  // A DWARF 5 split unit whose name is string index 0.
  constexpr uint64_t kDwoId = 0x1234;
  std::vector<uint8_t> abbrev{1, DW_TAG_compile_unit, DW_CHILDREN_no};
  appendULEB(abbrev, DW_AT_name);
  appendULEB(abbrev, DW_FORM_strx1);
  abbrev.insert(abbrev.end(), {0, 0, 0});
  std::vector<uint8_t> info;
  append<uint32_t>(info, 0); // length is filled in below
  append<uint16_t>(info, 5);
  append<uint8_t>(info, DW_UT_split_compile);
  append<uint8_t>(info, sizeof(uintptr_t));
  append<uint32_t>(info, 0); // abbreviation offset
  append<uint64_t>(info, kDwoId);
  appendULEB(info, 1);
  info.push_back(0); // DW_AT_name
  overwrite<uint32_t>(info, 0, folly::to_narrow(info.size() - 4));
  const std::vector<uint8_t> strings{'u', 0};

  for (const auto is64Bit : {false, true}) {
    SCOPED_TRACE(is64Bit);
    // The unit's .debug_str_offsets contribution: a header, then entry 0.
    std::vector<uint8_t> stringOffsets;
    if (is64Bit) {
      append<uint32_t>(stringOffsets, std::numeric_limits<uint32_t>::max());
      append<uint64_t>(stringOffsets, 12);
    } else {
      append<uint32_t>(stringOffsets, 8);
    }
    append<uint16_t>(stringOffsets, 5);
    append<uint16_t>(stringOffsets, 0);
    if (is64Bit) {
      append<uint64_t>(stringOffsets, 0);
    } else {
      append<uint32_t>(stringOffsets, 0);
    }
    CompilationUnit cu{};
    cu.debugSections.debugInfo = info;
    cu.debugSections.debugAbbrev = abbrev;
    cu.debugSections.debugStr = strings;
    cu.debugSections.debugStrOffsets = stringOffsets;
    cu.strOffsetsBase = 0; // the contribution start, as the index gives it

    ASSERT_TRUE(parseDwpCompilationUnit(cu, kDwoId));

    ASSERT_TRUE(cu.strOffsetsBase.has_value());
    EXPECT_EQ(uint64_t{is64Bit ? 16U : 8U}, *cu.strOffsetsBase);
  }
}

TEST(DwarfUtil, RejectsDwpUnitWithMismatchedDwoIdWithoutModifyingOutput) {
  const auto info = splitUnit(5, 0x1234);
  const auto abbrev = splitUnitAbbreviation(5);
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.debugSections.debugAbbrev = abbrev;

  EXPECT_FALSE(parseDwpCompilationUnit(cu, 0x4321));

  EXPECT_EQ(uint32_t{0}, cu.size);
  EXPECT_FALSE(cu.dwoId.has_value());
}

TEST(DwarfUtil, ResolvesStrxThroughDwarf64DwpContributionOfDwarf32Unit) {
  const std::vector<uint8_t> strings{'a', 0, 'b', 0};
  std::vector<uint8_t> stringOffsets(4);
  append<uint32_t>(stringOffsets, std::numeric_limits<uint32_t>::max());
  append<uint64_t>(stringOffsets, 20);
  append<uint16_t>(stringOffsets, 5);
  append<uint16_t>(stringOffsets, 0);
  append<uint64_t>(stringOffsets, 0);
  append<uint64_t>(stringOffsets, 2);
  CompilationUnit cu{};
  cu.is64Bit = false;
  cu.strOffsetsIs64Bit = false;
  cu.strOffsetsBase = 4;
  cu.debugSections.debugStr = strings;
  cu.debugSections.debugStrOffsets = stringOffsets;
  const std::vector<uint8_t> info{1};
  DwarfCursor cursor(info);
  Die die{};

  setDwpStrOffsetsBase(cu);
  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_name, .form = DW_FORM_strx1},
      cursor);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ("b", std::get<std::string_view>(result->attrValue));
}

TEST(DwarfUtil, DwpStrOffsetsBaseSaturatesInsteadOfWrapping) {
  for (const auto is64Bit : {false, true}) {
    SCOPED_TRACE(is64Bit);
    CompilationUnit cu{};
    cu.strOffsetsIs64Bit = is64Bit;
    cu.strOffsetsBase =
        std::numeric_limits<uint64_t>::max() - (is64Bit ? 15 : 7);

    setDwpStrOffsetsBase(cu);

    ASSERT_TRUE(cu.strOffsetsBase.has_value());
    EXPECT_EQ(std::numeric_limits<uint64_t>::max(), *cu.strOffsetsBase);
  }

  CompilationUnit cu{};
  cu.strOffsetsIs64Bit = false;
  cu.strOffsetsBase = 0;

  setDwpStrOffsetsBase(cu);

  ASSERT_TRUE(cu.strOffsetsBase.has_value());
  EXPECT_EQ(uint64_t{8}, *cu.strOffsetsBase);
}

TEST(DwarfUtil, DwpRnglistsBaseSaturatesInsteadOfWrapping) {
  for (const auto is64Bit : {false, true}) {
    SCOPED_TRACE(is64Bit);
    CompilationUnit cu{};
    cu.is64Bit = is64Bit;
    cu.rnglistsBase =
        std::numeric_limits<uint64_t>::max() - (is64Bit ? 19 : 11);

    setDwpRnglistsBase(cu);

    ASSERT_TRUE(cu.rnglistsBase.has_value());
    EXPECT_EQ(std::numeric_limits<uint64_t>::max(), *cu.rnglistsBase);
  }

  CompilationUnit cu{};
  cu.is64Bit = false;

  setDwpRnglistsBase(cu);

  ASSERT_TRUE(cu.rnglistsBase.has_value());
  EXPECT_EQ(uint64_t{12}, *cu.rnglistsBase);

  cu.rnglistsBase = 0x40;

  setDwpRnglistsBase(cu);

  ASSERT_TRUE(cu.rnglistsBase.has_value());
  EXPECT_EQ(uint64_t{0x4c}, *cu.rnglistsBase);
}

TEST(DwarfUtil, DwpLoclistsBaseSkipsListTableHeader) {
  for (const auto is64Bit : {false, true}) {
    SCOPED_TRACE(is64Bit);
    CompilationUnit cu{};
    cu.is64Bit = is64Bit;
    cu.loclistsBase = 0x40;

    setDwpLoclistsBase(cu);

    ASSERT_TRUE(cu.loclistsBase.has_value());
    EXPECT_EQ(uint64_t{is64Bit ? 0x54U : 0x4cU}, *cu.loclistsBase);

    cu.loclistsBase = std::numeric_limits<uint64_t>::max() - 1;

    setDwpLoclistsBase(cu);

    EXPECT_EQ(std::numeric_limits<uint64_t>::max(), *cu.loclistsBase);
  }
}

TEST(DwarfUtil, ParsesAbbreviationDeclaration) {
  const auto bytes = abbreviation();
  DwarfCursor cursor(bytes, 0x20);

  auto result = readAbbreviation(cursor);

  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result->has_value());
  const auto& abbr = **result;
  EXPECT_EQ(uint64_t{1}, abbr.code);
  EXPECT_EQ(uint64_t{DW_TAG_compile_unit}, abbr.tag);
  EXPECT_TRUE(abbr.hasChildren);
  EXPECT_EQ(bytes.data() + 3, abbr.attributes.data());
  EXPECT_EQ(size_t{4}, abbr.attributes.size());
  EXPECT_EQ(size_t{0x27}, cursor.offset());
}

TEST(DwarfUtil, ReadsAbbreviationTableTerminator) {
  const std::vector<uint8_t> bytes{0};
  DwarfCursor cursor(bytes);

  auto result = readAbbreviation(cursor);

  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result->has_value());
  EXPECT_TRUE(cursor.empty());
}

TEST(DwarfUtil, RejectsEveryTruncatedAbbreviationPrefix) {
  const auto bytes = abbreviation();
  for (size_t size = 0; size < bytes.size() - 1; ++size) {
    SCOPED_TRACE(size);
    DwarfCursor cursor(std::span<const uint8_t>{bytes}.first(size));
    auto result = readAbbreviation(cursor);
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
  }
}

TEST(DwarfUtil, RejectsInvalidAbbreviationChildrenMarker) {
  auto bytes = abbreviation();
  bytes[2] = 2;
  DwarfCursor cursor(bytes);

  auto result = readAbbreviation(cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
  EXPECT_EQ(size_t{2}, result.error().offset);
}

TEST(DwarfUtil, RejectsZeroAbbreviationTag) {
  const std::vector<uint8_t> bytes{1, 0, DW_CHILDREN_no, 0, 0};
  DwarfCursor cursor(bytes);

  auto result = readAbbreviation(cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
  EXPECT_EQ(size_t{1}, result.error().offset);
}

TEST(DwarfUtil, RejectsMismatchedAttributeSpecTerminator) {
  const std::vector<uint8_t> bytes{DW_AT_name, 0};
  DwarfCursor cursor(bytes);

  auto result = readAttributeSpec(cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
  EXPECT_EQ(size_t{0}, result.error().offset);
}

TEST(DwarfUtil, ParsesImplicitConstantAttributeSpec) {
  const std::vector<uint8_t> bytes{
      DW_AT_decl_line, DW_FORM_implicit_const, 0x7f};
  DwarfCursor cursor(bytes);

  auto result = readAttributeSpec(cursor);

  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result->has_value());
  EXPECT_EQ(uint64_t{DW_AT_decl_line}, (**result).name);
  EXPECT_EQ(uint64_t{DW_FORM_implicit_const}, (**result).form);
  EXPECT_EQ(int64_t{-1}, (**result).implicitConst);
}

TEST(DwarfUtil, ParsesDieAndResolvesAbbreviation) {
  const std::vector<uint8_t> info{1};
  const auto abbrev = abbreviation();
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.debugSections.debugAbbrev = abbrev;
  cu.size = static_cast<uint32_t>(info.size());
  cu.abbrevOffset = 0;

  auto result = getDieAtOffset(cu, 0);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(uint64_t{1}, result->code);
  EXPECT_EQ(uint8_t{1}, result->attrOffset);
  EXPECT_EQ(uint64_t{DW_TAG_compile_unit}, result->abbr.tag);
}

TEST(DwarfUtil, RejectsTruncatedDieCode) {
  const std::vector<uint8_t> info{0x80};
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.size = static_cast<uint32_t>(info.size());

  auto result = getDieAtOffset(cu, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
}

TEST(DwarfUtil, RejectsDieOutsideCompilationUnit) {
  const std::vector<uint8_t> info{0};
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.size = static_cast<uint32_t>(info.size());

  auto result = getDieAtOffset(cu, 2);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_offset, result.error().code);
}

TEST(DwarfUtil, RejectsMissingAbbreviationCode) {
  const std::vector<uint8_t> info{2};
  const auto abbrev = abbreviation();
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.debugSections.debugAbbrev = abbrev;
  cu.size = static_cast<uint32_t>(info.size());
  cu.abbrevOffset = 0;

  auto result = getDieAtOffset(cu, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
}

TEST(DwarfUtil, RejectsOutOfRangeAbbreviationOffset) {
  const std::vector<uint8_t> info{1};
  const auto abbrev = abbreviation();
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.debugSections.debugAbbrev = abbrev;
  cu.size = static_cast<uint32_t>(info.size());
  cu.abbrevOffset = 99;

  auto result = getDieAtOffset(cu, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_offset, result.error().code);
}

TEST(DwarfUtil, GetCompilationUnitsRejectsMalformedAbbreviation) {
  auto info = dwarf4Header();
  overwrite<uint32_t>(info, 0, 8);
  info.push_back(1);
  const std::vector<uint8_t> abbrev{0x80};
  DebugSections sections{};
  sections.debugInfo = info;
  sections.debugAbbrev = abbrev;

  auto result = getCompilationUnits(nullptr, sections, 0);

  EXPECT_EQ(info.size(), result.mainCompilationUnit.size);
  EXPECT_FALSE(result.splitCU.has_value());
}

TEST(DwarfUtil, FindDefinitionDiePropagatesInvalidReference) {
  const uint32_t invalidOffset = 0x100;
  std::vector<uint8_t> info(sizeof(invalidOffset));
  std::memcpy(info.data(), &invalidOffset, sizeof(invalidOffset));
  const std::vector<uint8_t> attributes{
      DW_AT_specification, DW_FORM_ref4, 0, 0};
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.size = static_cast<uint32_t>(info.size());
  Die die{
      .is64Bit = false,
      .attrOffset = 0,
      .offset = 0,
      .code = 1,
      .abbr =
          {
              .code = 1,
              .tag = DW_TAG_subprogram,
              .hasChildren = false,
              .attributes = attributes,
          },
  };

  auto result = findDefinitionDie(cu, die);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_offset, result.error().code);
}

TEST(DwarfUtil, FindDefinitionDieResolvesRefAddrAsSectionOffset) {
  // CU covers [0x10, 0x30). The target null DIE lives at absolute 0x10,
  // so only a section-relative lookup finds it.
  std::vector<uint8_t> info(0x30);
  // Referencing DIE at 0x20: DW_AT_specification/DW_FORM_ref_addr = 0x10.
  info[0x20] = 0x10;
  const std::vector<uint8_t> attributes{
      DW_AT_specification, DW_FORM_ref_addr, 0, 0};
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.offset = 0x10;
  cu.size = 0x20;
  Die die{
      .is64Bit = false,
      .attrOffset = 0,
      .offset = 0x20,
      .code = 1,
      .abbr =
          {
              .code = 1,
              .tag = DW_TAG_subprogram,
              .hasChildren = false,
              .attributes = attributes,
          },
  };

  auto result = findDefinitionDie(cu, die);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(uint64_t{0x10}, result->offset);
}

TEST(DwarfUtil, FindDefinitionDieRejectsCrossCuRefAddr) {
  // Same CU as above, but the ref_addr points outside it: a cross-CU
  // reference reports invalid_offset instead of resolving in the wrong CU.
  std::vector<uint8_t> info(0x30);
  // Referencing DIE at 0x20: DW_AT_specification/DW_FORM_ref_addr = 0x08,
  // absolute and outside [0x10, 0x30).
  info[0x20] = 0x08;
  const std::vector<uint8_t> attributes{
      DW_AT_specification, DW_FORM_ref_addr, 0, 0};
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.offset = 0x10;
  cu.size = 0x20;
  Die die{
      .is64Bit = false,
      .attrOffset = 0,
      .offset = 0x20,
      .code = 1,
      .abbr =
          {
              .code = 1,
              .tag = DW_TAG_subprogram,
              .hasChildren = false,
              .attributes = attributes,
          },
  };

  auto result = findDefinitionDie(cu, die);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_offset, result.error().code);
}

TEST(DwarfUtil, ReadAttributeRejectsTruncatedFixedValue) {
  const std::vector<uint8_t> bytes{0x01, 0x02, 0x03};
  DwarfCursor cursor(bytes);
  CompilationUnit cu{};
  Die die{};

  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_decl_line, .form = DW_FORM_data4},
      cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
  EXPECT_EQ(size_t{0}, cursor.offset());
}

TEST(DwarfUtil, ReadAttributeRejectsTruncatedBlock) {
  const std::vector<uint8_t> bytes{4, 0x01, 0x02};
  DwarfCursor cursor(bytes);
  CompilationUnit cu{};
  Die die{};

  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_location, .form = DW_FORM_block1},
      cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
}

TEST(DwarfUtil, ReadAttributeRejectsUnterminatedString) {
  const std::vector<uint8_t> bytes{'f', 'o', 'o'};
  DwarfCursor cursor(bytes);
  CompilationUnit cu{};
  Die die{};

  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_name, .form = DW_FORM_string},
      cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::unterminated_string, result.error().code);
}

TEST(DwarfUtil, ReadAttributeRejectsUnknownForm) {
  const std::vector<uint8_t> bytes;
  DwarfCursor cursor(bytes);
  CompilationUnit cu{};
  Die die{};

  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_name, .form = uint64_t{0xffff}},
      cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
}

TEST(DwarfUtil, ReadAttributeResolvesIndirectForm) {
  const std::vector<uint8_t> bytes{DW_FORM_data1, 0x2a};
  DwarfCursor cursor(bytes);
  CompilationUnit cu{};
  Die die{};

  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_decl_line, .form = DW_FORM_indirect},
      cursor);

  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(uint64_t{DW_FORM_data1}, result->spec.form);
  EXPECT_EQ(uint64_t{0x2a}, std::get<uint64_t>(result->attrValue));
}

TEST(DwarfUtil, ReadAttributeReadsEmbeddedValueForms) {
  // DW_FORM_flag_present and DW_FORM_implicit_const carry their value in the
  // form itself and consume no bytes; DW_FORM_sdata reads a single SLEB.
  {
    const std::vector<uint8_t> bytes;
    DwarfCursor cursor(bytes);
    CompilationUnit cu{};
    Die die{};

    auto result = readAttribute(
        cu,
        die,
        AttributeSpec{.name = DW_AT_external, .form = DW_FORM_flag_present},
        cursor);

    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(uint64_t{1}, std::get<uint64_t>(result->attrValue));
    EXPECT_EQ(0, cursor.offset());
  }
  {
    const std::vector<uint8_t> bytes;
    DwarfCursor cursor(bytes);
    CompilationUnit cu{};
    Die die{};

    auto result = readAttribute(
        cu,
        die,
        AttributeSpec{
            .name = DW_AT_decl_line,
            .form = DW_FORM_implicit_const,
            .implicitConst = -1},
        cursor);

    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(
        std::numeric_limits<uint64_t>::max(),
        std::get<uint64_t>(result->attrValue));
    EXPECT_EQ(0, cursor.offset());
  }
  {
    const std::vector<uint8_t> bytes{0x7f};
    DwarfCursor cursor(bytes);
    CompilationUnit cu{};
    Die die{};

    auto result = readAttribute(
        cu,
        die,
        AttributeSpec{.name = DW_AT_decl_line, .form = DW_FORM_sdata},
        cursor);

    ASSERT_TRUE(result.hasValue());
    EXPECT_EQ(
        std::numeric_limits<uint64_t>::max(),
        std::get<uint64_t>(result->attrValue));
  }
}

TEST(DwarfUtil, ForEachAttributeReturnsNextDieOffset) {
  const std::vector<uint8_t> info{'f', 'o', 'o', 0};
  const std::vector<uint8_t> attributes{DW_AT_name, DW_FORM_string, 0, 0};
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.size = static_cast<uint32_t>(info.size());
  Die die{
      .abbr =
          {
              .attributes = attributes,
          },
  };
  std::string_view name;

  auto result = forEachAttribute(cu, die, [&](const Attribute& attr) {
    name = std::get<std::string_view>(attr.attrValue);
    return true;
  });

  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result->has_value());
  EXPECT_EQ(info.size(), **result);
  EXPECT_EQ("foo", name);
}

TEST(DwarfUtil, ForEachAttributeReportsEarlyStop) {
  const std::vector<uint8_t> info{0x2a};
  const std::vector<uint8_t> attributes{DW_AT_decl_line, DW_FORM_data1, 0, 0};
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.size = static_cast<uint32_t>(info.size());
  Die die{
      .abbr =
          {
              .attributes = attributes,
          },
  };

  auto result = forEachAttribute(cu, die, [](const Attribute&) {
    return false;
  });

  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result->has_value());
}

TEST(DwarfUtil, GetAttributeRejectsTypeMismatch) {
  const std::vector<uint8_t> info{0x2a};
  const std::vector<uint8_t> attributes{DW_AT_name, DW_FORM_data1, 0, 0};
  CompilationUnit cu{};
  cu.debugSections.debugInfo = info;
  cu.size = static_cast<uint32_t>(info.size());
  Die die{
      .abbr =
          {
              .attributes = attributes,
          },
  };

  auto result = getAttribute<std::string_view>(cu, die, DW_AT_name);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
}

TEST(DwarfUtil, ReadAttributeRejectsInvalidStringIndex) {
  const uint32_t invalidStringOffset = 0x100;
  std::vector<uint8_t> stringOffsets(sizeof(invalidStringOffset));
  std::memcpy(
      stringOffsets.data(), &invalidStringOffset, sizeof(invalidStringOffset));
  const std::vector<uint8_t> strings{'x', 0};
  const std::vector<uint8_t> info{0};
  DwarfCursor cursor(info);
  CompilationUnit cu{};
  cu.debugSections.debugStrOffsets = stringOffsets;
  cu.debugSections.debugStr = strings;
  cu.strOffsetsBase = 0;
  Die die{};

  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_name, .form = DW_FORM_strx1},
      cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_offset, result.error().code);
}

TEST(DwarfUtil, ReadAttributeUsesCompilationUnitAddressSize) {
  std::vector<uint8_t> addresses;
  append<uint32_t>(addresses, 0x12345678);
  const std::vector<uint8_t> info{0};
  DwarfCursor cursor(info);
  CompilationUnit cu{};
  cu.addrSize = sizeof(uint32_t);
  cu.addrBase = 0;
  cu.debugSections.debugAddr = addresses;
  Die die{};

  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_low_pc, .form = DW_FORM_addrx1},
      cursor);

  ASSERT_TRUE(result.hasValue());
  const auto* value = std::get_if<uint64_t>(&result->attrValue);
  ASSERT_NE(nullptr, value);
  EXPECT_EQ(uint64_t{0x12345678}, *value);
}

TEST(DwarfUtil, CollectsAddressBaseAfterIndexedLowPc) {
  struct AddressForm {
    uint64_t form;
    size_t width;
  };
  constexpr AddressForm kAddressForms[] = {
      {DW_FORM_addrx, 1},
      {DW_FORM_addrx1, 1},
      {DW_FORM_addrx2, 2},
      {DW_FORM_addrx3, 3},
      {DW_FORM_addrx4, 4},
      {DW_FORM_GNU_addr_index, 1},
  };
  constexpr uint32_t kAddressBase = 8;
  constexpr uintptr_t kLowPc = 0x2000;
  constexpr char kDirectory[] = "/build";

  std::vector<uint8_t> addresses;
  append<uint32_t>(addresses, 4 + 2 * sizeof(uintptr_t));
  append<uint16_t>(addresses, 5);
  append<uint8_t>(addresses, sizeof(uintptr_t));
  append<uint8_t>(addresses, 0);
  append<uintptr_t>(addresses, 0x1000);
  append<uintptr_t>(addresses, kLowPc);

  for (const auto& addressForm : kAddressForms) {
    SCOPED_TRACE(addressForm.form);
    std::vector<uint8_t> abbrev;
    appendULEB(abbrev, 1);
    appendULEB(abbrev, DW_TAG_compile_unit);
    append<uint8_t>(abbrev, DW_CHILDREN_no);
    appendULEB(abbrev, DW_AT_low_pc);
    appendULEB(abbrev, addressForm.form);
    appendULEB(abbrev, DW_AT_addr_base);
    appendULEB(abbrev, DW_FORM_sec_offset);
    appendULEB(abbrev, DW_AT_comp_dir);
    appendULEB(abbrev, DW_FORM_string);
    abbrev.insert(abbrev.end(), {0, 0, 0});

    std::vector<uint8_t> info;
    append<uint32_t>(info, 0);
    append<uint16_t>(info, 5);
    append<uint8_t>(info, DW_UT_compile);
    append<uint8_t>(info, sizeof(uintptr_t));
    append<uint32_t>(info, 0);
    appendULEB(info, 1);
    append<uint8_t>(info, 1); // index of kLowPc
    info.insert(info.end(), addressForm.width - 1, 0);
    append<uint32_t>(info, kAddressBase);
    info.insert(info.end(), std::begin(kDirectory), std::end(kDirectory));
    overwrite<uint32_t>(
        info, 0, folly::to_narrow(info.size() - sizeof(uint32_t)));

    DebugSections sections{};
    sections.debugInfo = info;
    sections.debugAbbrev = abbrev;
    sections.debugAddr = addresses;
    const auto units = getCompilationUnits(nullptr, sections, 0);
    const auto& cu = units.mainCompilationUnit;

    ASSERT_TRUE(cu.addrBase.has_value());
    EXPECT_EQ(kAddressBase, *cu.addrBase);
    EXPECT_EQ(kDirectory, cu.compDir);
    auto die = getDieAtOffset(cu, cu.firstDie);
    ASSERT_TRUE(die.hasValue());
    auto lowPc = getAttribute<uint64_t>(cu, *die, DW_AT_low_pc);
    ASSERT_TRUE(lowPc.hasValue());
    ASSERT_TRUE(lowPc->has_value());
    EXPECT_EQ(kLowPc, **lowPc);

    overwrite<uint8_t>(info, die->offset + die->attrOffset, 2);
    auto invalidLowPc = getAttribute<uint64_t>(cu, *die, DW_AT_low_pc);
    ASSERT_TRUE(invalidLowPc.hasError());
    EXPECT_EQ(DwarfParseErrorCode::invalid_offset, invalidLowPc.error().code);
  }
}

TEST(DwarfUtil, ReadAttributeRejectsMissingAddressBase) {
  const std::vector<uint8_t> addresses(sizeof(uint64_t));
  const std::vector<uint8_t> info{0};
  DwarfCursor cursor(info);
  CompilationUnit cu{};
  cu.addrSize = sizeof(uint64_t);
  cu.debugSections.debugAddr = addresses;
  Die die{};

  auto result = readAttribute(
      cu,
      die,
      AttributeSpec{.name = DW_AT_low_pc, .form = DW_FORM_addrx1},
      cursor);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
}

TEST(DwarfUtil, MissingIndexBaseIsInvalid) {
  // Without its base attribute, an index cannot be resolved; reading the
  // section from its start would misread the table header as entries.
  struct IndexedForm {
    uint64_t name;
    uint64_t form;
  };
  constexpr IndexedForm kIndexedForms[] = {
      {DW_AT_ranges, DW_FORM_rnglistx},
      {DW_AT_location, DW_FORM_loclistx},
      {DW_AT_name, DW_FORM_strx1},
  };
  for (const auto& indexedForm : kIndexedForms) {
    SCOPED_TRACE(indexedForm.form);
    const std::vector<uint8_t> info{0};
    DwarfCursor cursor(info);
    CompilationUnit cu{};
    cu.version = 5;
    cu.addrSize = sizeof(uint64_t);
    Die die{};

    auto result = readAttribute(
        cu,
        die,
        AttributeSpec{.name = indexedForm.name, .form = indexedForm.form},
        cursor);

    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
  }
}

TEST(DwarfUtil, FindsAddressInLegacyRangeList) {
  std::vector<uint8_t> ranges;
  append<uint64_t>(ranges, std::numeric_limits<uint64_t>::max());
  append<uint64_t>(ranges, 0x1000);
  append<uint64_t>(ranges, 0x10);
  append<uint64_t>(ranges, 0x20);
  append<uint64_t>(ranges, 0);
  append<uint64_t>(ranges, 0);
  const auto cu = rangeUnit(4, ranges, {});

  auto match = isAddressInRangeList(cu, 0x1015, std::nullopt, 0);
  auto miss = isAddressInRangeList(cu, 0x1020, std::nullopt, 0);

  ASSERT_TRUE(match.hasValue());
  EXPECT_TRUE(*match);
  ASSERT_TRUE(miss.hasValue());
  EXPECT_FALSE(*miss);
}

TEST(DwarfUtil, LegacyRangeDefaultsToZeroBase) {
  std::vector<uint8_t> ranges;
  append<uint64_t>(ranges, 0x10);
  append<uint64_t>(ranges, 0x20);
  append<uint64_t>(ranges, 0);
  append<uint64_t>(ranges, 0);
  const auto cu = rangeUnit(4, ranges, {});

  auto result = isAddressInRangeList(cu, 0x15, std::nullopt, 0);

  ASSERT_TRUE(result.hasValue());
  EXPECT_TRUE(*result);
}

TEST(DwarfUtil, RecoversWhenLegacyRangePrecedesBaseSelection) {
  std::vector<uint8_t> ranges;
  append<uint64_t>(ranges, 0x30);
  append<uint64_t>(ranges, 0x40);
  append<uint64_t>(ranges, std::numeric_limits<uint64_t>::max());
  append<uint64_t>(ranges, 0x1000);
  append<uint64_t>(ranges, 0x10);
  append<uint64_t>(ranges, 0x20);
  append<uint64_t>(ranges, 0);
  append<uint64_t>(ranges, 0);
  const auto cu = rangeUnit(4, ranges, {});

  auto result = isAddressInRangeList(cu, 0x1015, std::nullopt, 0);

  ASSERT_TRUE(result.hasValue());
  EXPECT_TRUE(*result);
}

TEST(DwarfUtil, RejectsEveryTruncatedLegacyRangeListPrefix) {
  std::vector<uint8_t> ranges;
  append<uint64_t>(ranges, 0x10);
  append<uint64_t>(ranges, 0x20);
  append<uint64_t>(ranges, 0);
  append<uint64_t>(ranges, 0);
  for (size_t size = 1; size < ranges.size(); ++size) {
    SCOPED_TRACE(size);
    auto cu = rangeUnit(4, std::span{ranges}.first(size), {});
    auto result = isAddressInRangeList(cu, 0x2000, uint64_t{0x1000}, 0);
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
  }
}

TEST(DwarfUtil, RejectsLegacyRangeEndpointOverflow) {
  std::vector<uint8_t> ranges;
  append<uint64_t>(ranges, 0x20);
  append<uint64_t>(ranges, 0x30);
  append<uint64_t>(ranges, 0);
  append<uint64_t>(ranges, 0);
  const auto cu = rangeUnit(4, ranges, {});

  auto result = isAddressInRangeList(
      cu, 0, std::numeric_limits<uint64_t>::max() - 0x10, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::integer_overflow, result.error().code);
}

TEST(DwarfUtil, FindsAddressInDirectDwarf5RangeEntries) {
  {
    std::vector<uint8_t> ranges{DW_RLE_start_end};
    append<uint64_t>(ranges, 0x1000);
    append<uint64_t>(ranges, 0x1020);
    ranges.push_back(DW_RLE_end_of_list);
    const auto cu = rangeUnit(5, {}, ranges);
    auto result = isAddressInRangeList(cu, 0x1010, std::nullopt, 0);
    ASSERT_TRUE(result.hasValue());
    EXPECT_TRUE(*result);
  }
  {
    std::vector<uint8_t> ranges{DW_RLE_start_length};
    append<uint64_t>(ranges, 0x1000);
    appendULEB(ranges, 0x20);
    ranges.push_back(DW_RLE_end_of_list);
    const auto cu = rangeUnit(5, {}, ranges);
    auto result = isAddressInRangeList(cu, 0x1010, std::nullopt, 0);
    ASSERT_TRUE(result.hasValue());
    EXPECT_TRUE(*result);
  }
  {
    std::vector<uint8_t> ranges{DW_RLE_base_address};
    append<uint64_t>(ranges, 0x1000);
    ranges.push_back(DW_RLE_offset_pair);
    appendULEB(ranges, 0x10);
    appendULEB(ranges, 0x20);
    ranges.push_back(DW_RLE_end_of_list);
    const auto cu = rangeUnit(5, {}, ranges);
    auto result = isAddressInRangeList(cu, 0x1015, std::nullopt, 0);
    ASSERT_TRUE(result.hasValue());
    EXPECT_TRUE(*result);
  }
  {
    std::vector<uint8_t> ranges{DW_RLE_start_end};
    append<uint32_t>(ranges, 0x1000);
    append<uint32_t>(ranges, 0x1020);
    ranges.push_back(DW_RLE_end_of_list);
    auto cu = rangeUnit(5, {}, ranges);
    cu.addrSize = sizeof(uint32_t);
    auto result = isAddressInRangeList(cu, 0x1010, std::nullopt, 0);
    ASSERT_TRUE(result.hasValue());
    EXPECT_TRUE(*result);
  }
}

TEST(DwarfUtil, FindsAddressInIndexedDwarf5RangeEntries) {
  std::vector<uint8_t> addresses;
  append<uint64_t>(addresses, 0x1000);
  append<uint64_t>(addresses, 0x1020);
  {
    std::vector<uint8_t> ranges{DW_RLE_startx_endx};
    appendULEB(ranges, 0);
    appendULEB(ranges, 1);
    ranges.push_back(DW_RLE_end_of_list);
    auto cu = rangeUnit(5, {}, ranges, addresses);
    cu.addrBase = 0;
    auto result = isAddressInRangeList(cu, 0x1010, std::nullopt, 0);
    ASSERT_TRUE(result.hasValue());
    EXPECT_TRUE(*result);
  }
  {
    std::vector<uint8_t> ranges{DW_RLE_startx_length};
    appendULEB(ranges, 0);
    appendULEB(ranges, 0x20);
    ranges.push_back(DW_RLE_end_of_list);
    auto cu = rangeUnit(5, {}, ranges, addresses);
    cu.addrBase = 0;
    auto result = isAddressInRangeList(cu, 0x1010, std::nullopt, 0);
    ASSERT_TRUE(result.hasValue());
    EXPECT_TRUE(*result);
  }
  {
    std::vector<uint8_t> ranges{DW_RLE_base_addressx};
    appendULEB(ranges, 0);
    ranges.push_back(DW_RLE_offset_pair);
    appendULEB(ranges, 0x10);
    appendULEB(ranges, 0x20);
    ranges.push_back(DW_RLE_end_of_list);
    auto cu = rangeUnit(5, {}, ranges, addresses);
    cu.addrBase = 0;
    auto result = isAddressInRangeList(cu, 0x1015, std::nullopt, 0);
    ASSERT_TRUE(result.hasValue());
    EXPECT_TRUE(*result);
  }
}

TEST(DwarfUtil, RejectsEveryTruncatedDwarf5RangeListPrefix) {
  std::vector<uint8_t> addresses;
  append<uint64_t>(addresses, 0x1000);
  append<uint64_t>(addresses, 0x1020);
  std::vector<uint8_t> ranges{DW_RLE_base_addressx};
  appendULEB(ranges, 0);
  ranges.push_back(DW_RLE_startx_endx);
  appendULEB(ranges, 0);
  appendULEB(ranges, 1);
  ranges.push_back(DW_RLE_startx_length);
  appendULEB(ranges, 0);
  appendULEB(ranges, 1);
  ranges.push_back(DW_RLE_offset_pair);
  appendULEB(ranges, 1);
  appendULEB(ranges, 2);
  ranges.push_back(DW_RLE_base_address);
  append<uint64_t>(ranges, 0x2000);
  ranges.push_back(DW_RLE_start_end);
  append<uint64_t>(ranges, 0x3000);
  append<uint64_t>(ranges, 0x3001);
  ranges.push_back(DW_RLE_start_length);
  append<uint64_t>(ranges, 0x4000);
  appendULEB(ranges, 1);
  ranges.push_back(DW_RLE_end_of_list);

  for (size_t size = 1; size < ranges.size(); ++size) {
    SCOPED_TRACE(size);
    auto cu = rangeUnit(5, {}, std::span{ranges}.first(size), addresses);
    cu.addrBase = 0;
    auto result = isAddressInRangeList(cu, 0x5000, std::nullopt, 0);
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
  }
}

TEST(DwarfUtil, RejectsInvalidDwarf5AddressIndex) {
  std::vector<uint8_t> addresses;
  append<uint64_t>(addresses, 0x1000);
  std::vector<uint8_t> ranges{DW_RLE_startx_endx};
  appendULEB(ranges, 0);
  appendULEB(ranges, 1);
  ranges.push_back(DW_RLE_end_of_list);
  auto cu = rangeUnit(5, {}, ranges, addresses);
  cu.addrBase = 0;

  auto result = isAddressInRangeList(cu, 0x1000, std::nullopt, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_offset, result.error().code);
}

TEST(DwarfUtil, RejectsDwarf5OffsetPairWithoutBaseAddress) {
  std::vector<uint8_t> ranges{DW_RLE_offset_pair};
  appendULEB(ranges, 0x10);
  appendULEB(ranges, 0x20);
  ranges.push_back(DW_RLE_end_of_list);
  const auto cu = rangeUnit(5, {}, ranges);

  auto result = isAddressInRangeList(cu, 0x1015, std::nullopt, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
}

TEST(DwarfUtil, RejectsDwarf5RangeEndpointOverflow) {
  std::vector<uint8_t> ranges{DW_RLE_start_length};
  append<uint64_t>(ranges, std::numeric_limits<uint64_t>::max() - 1);
  appendULEB(ranges, 4);
  ranges.push_back(DW_RLE_end_of_list);
  const auto cu = rangeUnit(5, {}, ranges);

  auto result = isAddressInRangeList(cu, 0, std::nullopt, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::integer_overflow, result.error().code);
}

TEST(DwarfUtil, RejectsIndexedDwarf5RangeEndpointOverflow) {
  std::vector<uint8_t> addresses;
  append<uint64_t>(addresses, std::numeric_limits<uint64_t>::max() - 1);
  std::vector<uint8_t> ranges{DW_RLE_startx_length};
  appendULEB(ranges, 0);
  appendULEB(ranges, 4);
  ranges.push_back(DW_RLE_end_of_list);
  auto cu = rangeUnit(5, {}, ranges, addresses);
  cu.addrBase = 0;

  auto result = isAddressInRangeList(cu, 0, std::nullopt, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::integer_overflow, result.error().code);
}

TEST(DwarfUtil, RejectsDwarf5OffsetPairBaseOverflow) {
  std::vector<uint8_t> ranges{DW_RLE_base_address};
  append<uint64_t>(ranges, std::numeric_limits<uint64_t>::max() - 0x10);
  ranges.push_back(DW_RLE_offset_pair);
  appendULEB(ranges, 0x10);
  appendULEB(ranges, 0x20);
  ranges.push_back(DW_RLE_end_of_list);
  const auto cu = rangeUnit(5, {}, ranges);

  auto result = isAddressInRangeList(cu, 0, std::nullopt, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::integer_overflow, result.error().code);
}

TEST(DwarfUtil, RejectsUnknownDwarf5RangeEntry) {
  const std::vector<uint8_t> ranges{0xff};
  const auto cu = rangeUnit(5, {}, ranges);

  auto result = isAddressInRangeList(cu, 0, std::nullopt, 0);

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
}

TEST(DwarfSection, Reads32And64BitChunks) {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, 2);
  bytes.push_back(0x11);
  bytes.push_back(0x22);
  append<uint32_t>(bytes, std::numeric_limits<uint32_t>::max());
  append<uint64_t>(bytes, 3);
  bytes.push_back(0x33);
  bytes.push_back(0x44);
  bytes.push_back(0x55);
  DwarfSection section(bytes);

  auto dwarf32 = section.next();
  ASSERT_TRUE(dwarf32.hasValue());
  ASSERT_TRUE(dwarf32->has_value());
  EXPECT_FALSE(section.is64Bit());
  EXPECT_EQ(size_t{2}, (**dwarf32).size());
  EXPECT_EQ(uint8_t{0x11}, (**dwarf32)[0]);
  EXPECT_EQ(uint8_t{0x22}, (**dwarf32)[1]);

  auto dwarf64 = section.next();
  ASSERT_TRUE(dwarf64.hasValue());
  ASSERT_TRUE(dwarf64->has_value());
  EXPECT_TRUE(section.is64Bit());
  EXPECT_EQ(size_t{3}, (**dwarf64).size());
  EXPECT_EQ(uint8_t{0x33}, (**dwarf64)[0]);
  EXPECT_EQ(uint8_t{0x55}, (**dwarf64)[2]);

  auto end = section.next();
  ASSERT_TRUE(end.hasValue());
  EXPECT_FALSE(end->has_value());
}

TEST(DwarfSection, ReadsEmptySectionAsEnd) {
  const std::vector<uint8_t> bytes;
  DwarfSection section(bytes);

  auto end = section.next();

  ASSERT_TRUE(end.hasValue());
  EXPECT_FALSE(end->has_value());
}

TEST(DwarfSection, RejectsTruncatedLengthHeader) {
  const std::vector<uint8_t> bytes{0x01, 0x02, 0x03};
  DwarfSection section(bytes);

  auto result = section.next();

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
  EXPECT_EQ(size_t{0}, result.error().offset);
}

TEST(DwarfSection, RejectsTruncatedChunk) {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, 4);
  bytes.push_back(0x01);
  bytes.push_back(0x02);
  DwarfSection section(bytes);

  auto result = section.next();

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::truncated, result.error().code);
  EXPECT_EQ(size_t{4}, result.error().offset);
}

TEST(DwarfSection, RejectsReservedInitialLength) {
  std::vector<uint8_t> bytes;
  append<uint32_t>(bytes, 0xfffffff0);
  DwarfSection section(bytes);

  auto result = section.next();

  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(DwarfParseErrorCode::invalid_value, result.error().code);
}

} // namespace
} // namespace folly::symbolizer

#endif
