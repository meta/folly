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

#include <folly/debugging/symbolizer/Elf.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <algorithm>
#include <cstring>
#include <string_view>

#include <glog/logging.h>

#include <folly/Conv.h>
#include <folly/Exception.h>
#include <folly/ScopeGuard.h>
#include <folly/debugging/symbolizer/detail/SignalSafeLibc.h>
#include <folly/lang/CString.h>
#include <folly/portability/Config.h>
#include <folly/portability/SysMman.h>
#include <folly/portability/Unistd.h>

#if FOLLY_HAVE_ELF

#ifndef STT_GNU_IFUNC
#define STT_GNU_IFUNC 10
#endif

#if defined(__ELF_NATIVE_CLASS)
#define FOLLY_ELF_NATIVE_CLASS __ELF_NATIVE_CLASS
#elif defined(__FreeBSD__)
#if defined(__LP64__)
#define FOLLY_ELF_NATIVE_CLASS 64
#else
#define FOLLY_ELF_NATIVE_CLASS 32
#endif
#elif defined(__ANDROID__)
#define FOLLY_ELF_NATIVE_CLASS __WORDSIZE
#endif // __ELF_NATIVE_CLASS

namespace folly {
namespace symbolizer {

namespace detail {

bool elfHasDotDotSegment(std::string_view path) noexcept {
  for (size_t i = 0; i < path.size();) {
    size_t end = i;
    while (end < path.size() && path[end] != '/') {
      ++end;
    }
    if (end - i == 2 && path[i] == '.' && path[i + 1] == '.') {
      return true;
    }
    i = end + 1;
  }
  return false;
}

} // namespace detail

void ElfFile::warmUp() noexcept {
  detail::signal_safe_libc::warmUp();
}

ElfFile::ElfFile() noexcept
    : fd_(-1),
      file_(static_cast<char*>(MAP_FAILED)),
      length_(0),
      fileId_(),
      baseAddress_(0) {}

ElfFile::ElfFile(const char* name, Options const& options)
    : fd_(-1),
      file_(static_cast<char*>(MAP_FAILED)),
      length_(0),
      fileId_(),
      baseAddress_(0) {
  open(name, options);
}

void ElfFile::open(const char* name, Options const& options) {
  auto r = openNoThrow(name, options);
  if (r == kSystemError) {
    throwSystemError(r.msg);
  } else if (r != kSuccess) {
    throw std::runtime_error(r.msg);
  }
}

ElfFile::OpenResult ElfFile::openNoThrow(
    const char* name, Options const& options) noexcept {
  FOLLY_SAFE_CHECK(fd_ == -1, "File already open");
  // Always close fd and unmap in case of failure along the way to avoid
  // check failure above if we leave fd != -1 and the object is recycled
  auto guard = makeGuard([&] { reset(); });
  detail::signal_safe_libc::strlcpy(filepath_, name, kFilepathMaxLen - 1);
  // O_NONBLOCK is ignored for regular files but keeps opening a fifo from
  // blocking; non-regular files are rejected below via fstat.
  fd_ = detail::signal_safe_libc::open(
      name, (options.writable() ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NONBLOCK);
  if (fd_ == -1) {
    return {kSystemError, "open"};
  }
  struct stat st;
  int r = detail::signal_safe_libc::fstat(fd_, &st);
  if (r == -1) {
    return {kSystemError, "fstat"};
  }
  // Only regular files can be meaningfully mapped; fstat follows symlinks,
  // so symlinked binaries keep working.
  if (!S_ISREG(st.st_mode)) {
    errno = EINVAL;
    return {kInvalidElfFile, "not a regular file"};
  }

  uint64_t mtime_ns = st.st_mtim.tv_sec * 1000'000'000LL + st.st_mtim.tv_nsec;
  fileId_ = ElfFileId{
      to_narrow(st.st_dev),
      to_narrow(st.st_ino),
      to_narrow(st.st_size),
      mtime_ns};

  length_ = st.st_size;
  int prot = PROT_READ;
  if (options.writable()) {
    prot |= PROT_WRITE;
  }
  file_ = static_cast<char*>(detail::signal_safe_libc::mmap(
      nullptr, length_, prot, MAP_SHARED, fd_, 0));
  if (file_ == MAP_FAILED) {
    return {kSystemError, "mmap"};
  }
  auto const initOpenResult = init();
  if (initOpenResult != kSuccess) {
    reset();
    errno = EINVAL;
    return initOpenResult;
  }
  guard.dismiss();
  return {kSuccess, nullptr};
}

ElfFile::OpenResult ElfFile::openAndFollow(
    const char* name, Options const& options) noexcept {
  auto result = openNoThrow(name, options);
  if (options.writable() || result != kSuccess) {
    return result;
  }

  /* NOTE .gnu_debuglink specifies only the name of the debugging info file
   * (with no directory components). GDB checks 3 different directories, but
   * ElfFile only supports the first version:
   *     - dirname(name)
   *     - dirname(name) + /.debug/
   *     - X/dirname(name)/ - where X is set in gdb's `debug-file-directory`.
   */
  auto dirend = detail::signal_safe_libc::strrchr(name, '/');
  // include ending '/' if any; a bare name lives in "./", so that the joined
  // path below stays under the directory even for an absolute debug name.
  const char* dir = name;
  auto dirlen = dirend != nullptr ? dirend + 1 - name : 0;
  if (dirlen == 0) {
    dir = "./";
    dirlen = 2;
  }

  auto debuginfo = getSectionByName(".gnu_debuglink");
  if (!debuginfo) {
    return result;
  }

  // The section starts with the filename, with any leading directory
  // components removed, followed by a zero byte.
  auto debugFileName = getSectionBody(*debuginfo);
  auto debugFileEnd =
      std::find(debugFileName.begin(), debugFileName.end(), uint8_t{0});
  if (debugFileEnd == debugFileName.end()) {
    return result;
  }
  // The name is stored verbatim and in practice is often a full path, which
  // this dirname-joined lookup deliberately does not resolve. Reject ".."
  // segments so a hostile name cannot escape the executable's directory via
  // the joined path; a rejection falls back to the original file below.
  const std::string_view debugName(
      reinterpret_cast<const char*>(debugFileName.data()),
      static_cast<size_t>(debugFileEnd - debugFileName.begin()));
  if (detail::elfHasDotDotSegment(debugName)) {
    return result;
  }
  auto debugFileLen = std::distance(debugFileName.begin(), debugFileEnd);
  if (dirlen + debugFileLen >= PATH_MAX) {
    return result;
  }

  char linkname[PATH_MAX];
  detail::signal_safe_libc::memcpy(linkname, dir, dirlen);
  detail::signal_safe_libc::memcpy(
      linkname + dirlen, debugFileName.data(), debugFileLen + 1);
  reset();
  result = openNoThrow(linkname, options);
  if (result == kSuccess) {
    return result;
  }
  return openNoThrow(name, options);
}

ElfFile::~ElfFile() {
  reset();
}

ElfFile::ElfFile(ElfFile&& other) noexcept
    : fd_(other.fd_),
      file_(other.file_),
      length_(other.length_),
      fileId_(other.fileId_),
      baseAddress_(other.baseAddress_) {
  // copy other.filepath_, leaving filepath_ zero-terminated, always.
  detail::signal_safe_libc::strlcpy(
      filepath_, other.filepath_, kFilepathMaxLen - 1);
  other.filepath_[0] = 0;
  other.fd_ = -1;
  other.file_ = static_cast<char*>(MAP_FAILED);
  other.length_ = 0;
  other.fileId_ = {};
  other.baseAddress_ = 0;
}

ElfFile& ElfFile::operator=(ElfFile&& other) noexcept {
  assert(this != &other);
  reset();

  // copy other.filepath_, leaving filepath_ zero-terminated, always.
  detail::signal_safe_libc::strlcpy(
      filepath_, other.filepath_, kFilepathMaxLen - 1);
  fd_ = other.fd_;
  file_ = other.file_;
  length_ = other.length_;
  fileId_ = other.fileId_;
  baseAddress_ = other.baseAddress_;

  other.filepath_[0] = 0;
  other.fd_ = -1;
  other.file_ = static_cast<char*>(MAP_FAILED);
  other.length_ = 0;
  other.fileId_ = {};
  other.baseAddress_ = 0;

  return *this;
}

void ElfFile::reset() noexcept {
  filepath_[0] = 0;

  if (file_ != MAP_FAILED) {
    detail::signal_safe_libc::munmap(file_, length_);
    file_ = static_cast<char*>(MAP_FAILED);
  }
  length_ = 0;
  baseAddress_ = 0;

  if (fd_ != -1) {
    detail::signal_safe_libc::close(fd_);
    fd_ = -1;
  }

  fileId_ = {};
}

ElfFile::OpenResult ElfFile::init() noexcept {
  if (length_ < 4) {
    return {kInvalidElfFile, "not an ELF file (too short)"};
  }

  std::array<char, SELFMAG> elfMagBuf = {{0, 0, 0, 0}};
  if (detail::signal_safe_libc::lseek(fd_, 0, SEEK_SET) != 0 ||
      detail::signal_safe_libc::read(fd_, elfMagBuf.data(), SELFMAG) !=
          SELFMAG) {
    return {kInvalidElfFile, "unable to read ELF file for magic number"};
  }
  if (detail::signal_safe_libc::memcmp(elfMagBuf.data(), ELFMAG, SELFMAG) !=
      0) {
    return {kInvalidElfFile, "invalid ELF magic"};
  }
  if (length_ < sizeof(ElfEhdr)) {
    return {kInvalidElfFile, "not an ELF file (too short)"};
  }
  char c;
  if (detail::signal_safe_libc::pread(fd_, &c, 1, length_ - 1) != 1) {
    auto msg =
        "The last bit of the mmaped memory is no longer valid. This may be "
        "caused by the original file being resized, "
        "deleted or otherwise modified.";
    return {kInvalidElfFile, msg};
  }

  if (detail::signal_safe_libc::lseek(fd_, 0, SEEK_SET) != 0) {
    return {
        kInvalidElfFile,
        "unable to reset file descriptor after reading ELF magic number"};
  }

  auto& elfHeader = this->elfHeader();

#define EXPECTED_CLASS P1(ELFCLASS, FOLLY_ELF_NATIVE_CLASS)
#define P1(a, b) P2(a, b)
#define P2(a, b) a##b
  // Validate ELF class (32/64 bits)
  if (elfHeader.e_ident[EI_CLASS] != EXPECTED_CLASS) {
    return {kInvalidElfFile, "invalid ELF class"};
  }
#undef P1
#undef P2
#undef EXPECTED_CLASS

  // Validate ELF data encoding (LSB/MSB)
  static constexpr auto kExpectedEncoding =
      kIsLittleEndian ? ELFDATA2LSB : ELFDATA2MSB;
  if (elfHeader.e_ident[EI_DATA] != kExpectedEncoding) {
    return {kInvalidElfFile, "invalid ELF encoding"};
  }

  // Validate ELF version (1)
  if (elfHeader.e_ident[EI_VERSION] != EV_CURRENT ||
      elfHeader.e_version != EV_CURRENT) {
    return {kInvalidElfFile, "invalid ELF version"};
  }

  // We only support executable and shared object files
  if (elfHeader.e_type != ET_REL && elfHeader.e_type != ET_EXEC &&
      elfHeader.e_type != ET_DYN && elfHeader.e_type != ET_CORE) {
    return {kInvalidElfFile, "invalid ELF file type"};
  }

  // We support executable and shared object files and extracting debug info
  // from relocatable objects (.dwo sections in .o/.dwo files). The e_phnum and
  // e_phentsize header fields are not required for relocatable files.
  // https://docs.oracle.com/cd/E19620-01/805-4693/6j4emccrq/index.html
  if (elfHeader.e_type != ET_REL) {
    if (elfHeader.e_phnum == 0) {
      return {kInvalidElfFile, "no program header!"};
    }

    if (elfHeader.e_phentsize != sizeof(ElfPhdr)) {
      return {kInvalidElfFile, "invalid program header entry size"};
    }
  }

  if (elfHeader.e_shentsize != sizeof(ElfShdr)) {
    if (elfHeader.e_shentsize != 0 || elfHeader.e_type != ET_CORE) {
      return {kInvalidElfFile, "invalid section header entry size"};
    }
  }

  // Program headers are sorted by load address, so the first PT_LOAD
  // header gives us the base address.
  if (elfHeader.e_type != ET_REL) {
    const ElfPhdr* programHeader = iterateProgramHeaders([](auto& h) {
      return h.p_type == PT_LOAD;
    });

    if (!programHeader) {
      return {kInvalidElfFile, "could not find base address"};
    }
    baseAddress_ = programHeader->p_vaddr;
  }

  return {kSuccess, nullptr};
}

size_t ElfFile::getNumSections() const noexcept {
  // Do not use elfHeader().e_shnum directly — it is a 16-bit field that
  // overflows for ELFs with >= SHN_LORESERVE (0xFF00) sections.
  // When e_shnum == 0, the real count is in sh_size of section header 0.
  size_t shnum = elfHeader().e_shnum;
  if (shnum == 0 && elfHeader().e_shoff != 0) {
    const auto* sectionZero = atIfValid<ElfShdr>(elfHeader().e_shoff);
    shnum = sectionZero == nullptr ? 0 : sectionZero->sh_size;
  }
  return shnum;
}

size_t ElfFile::getSectionHeaderStrIndex() const noexcept {
  // Do not use elfHeader().e_shstrndx directly — when the string table
  // index >= SHN_LORESERVE, it is set to SHN_XINDEX (0xFFFF) and the
  // real index is in sh_link of section header 0.
  size_t shstrndx = elfHeader().e_shstrndx;
  if (shstrndx == SHN_XINDEX && elfHeader().e_shoff != 0) {
    const auto* sectionZero = atIfValid<ElfShdr>(elfHeader().e_shoff);
    shstrndx = sectionZero == nullptr ? SHN_UNDEF : sectionZero->sh_link;
  }
  return shstrndx;
}

const ElfShdr* ElfFile::getSectionByIndex(size_t idx) const noexcept {
  if (idx >= getNumSections()) {
    return nullptr;
  }
  size_t relativeOffset;
  size_t sectionOffset;
  if (!folly::checked_mul(&relativeOffset, idx, sizeof(ElfShdr)) ||
      !folly::checked_add(
          &sectionOffset,
          static_cast<size_t>(elfHeader().e_shoff),
          relativeOffset)) {
    return nullptr;
  }
  return atIfValid<ElfShdr>(sectionOffset);
}

std::span<const uint8_t> ElfFile::getSectionBody(
    const ElfShdr& section) const noexcept {
  if (section.sh_type == SHT_NOBITS) {
    return {};
  }
  size_t end;
  if (!folly::checked_add(
          &end,
          static_cast<size_t>(section.sh_offset),
          static_cast<size_t>(section.sh_size)) ||
      end > length_) {
    return {};
  }
  return std::span(
      reinterpret_cast<const uint8_t*>(file_ + section.sh_offset),
      section.sh_size);
}

std::span<const uint8_t> ElfFile::getSegmentBody(
    const ElfPhdr& segment) const noexcept {
  size_t end;
  if (!folly::checked_add(
          &end,
          static_cast<size_t>(segment.p_offset),
          static_cast<size_t>(segment.p_filesz)) ||
      end > length_) {
    return {};
  }
  return std::span(
      reinterpret_cast<const uint8_t*>(file_ + segment.p_offset),
      segment.p_filesz);
}

bool ElfFile::validateStringTable(const ElfShdr& stringTable) const noexcept {
  if (stringTable.sh_type != SHT_STRTAB) {
    return false;
  }
  const auto body = getSectionBody(stringTable);
  if (body.size() != stringTable.sh_size) {
    return false;
  }
  if (stringTable.sh_size == 0) {
    // Even an empty table must start inside the file.
    return stringTable.sh_offset <= length_;
  }
  // First and last bytes must be 0
  return body.front() == 0 && body.back() == 0;
}

const char* ElfFile::getString(
    const ElfShdr& stringTable, size_t offset) const noexcept {
  if (!validateStringTable(stringTable) || offset >= stringTable.sh_size) {
    return nullptr;
  }

  return file_ + stringTable.sh_offset + offset;
}

const char* ElfFile::getSectionName(const ElfShdr& section) const noexcept {
  auto shstrndx = getSectionHeaderStrIndex();
  if (shstrndx == SHN_UNDEF) {
    return nullptr; // no section name string table
  }

  auto stringSection = getSectionByIndex(shstrndx);
  if (!stringSection) {
    return nullptr;
  }
  return getString(*stringSection, section.sh_name);
}

const ElfShdr* ElfFile::getSectionByName(const char* name) const noexcept {
  if (name == nullptr) {
    return nullptr;
  }
  const std::string_view requestedName{name};
  auto shstrndx = getSectionHeaderStrIndex();
  if (shstrndx == SHN_UNDEF) {
    return nullptr; // no section name string table
  }

  auto stringSection = getSectionByIndex(shstrndx);
  if (!stringSection) {
    return nullptr;
  }
  const ElfShdr& sectionNames = *stringSection;
  if (!validateStringTable(sectionNames)) {
    return nullptr;
  }
  const char* sectionNameTable = file_ + sectionNames.sh_offset;

  // Find section with the appropriate sh_name offset
  const ElfShdr* foundSection = iterateSections([&](const ElfShdr& sh) {
    if (sh.sh_name >= sectionNames.sh_size) {
      return false;
    }
    return requestedName == sectionNameTable + sh.sh_name;
  });
  return foundSection;
}

ElfFile::Symbol ElfFile::getDefinitionByAddress(
    uintptr_t address) const noexcept {
  Symbol foundSymbol{nullptr, nullptr};

  auto findSection = [&, address](const ElfShdr& section) {
    auto findSymbols = [&, address](const ElfSym& sym) {
      if (sym.st_shndx == SHN_UNDEF) {
        return false; // not a definition
      }
      if (address >= sym.st_value && address - sym.st_value < sym.st_size) {
        foundSymbol.first = &section;
        foundSymbol.second = &sym;
        return true;
      }

      return false;
    };

    return iterateSymbolsWithTypes<STT_OBJECT, STT_FUNC, STT_GNU_IFUNC>(
        section, findSymbols);
  };

  // Try the .dynsym section first if it exists, it's smaller.
  (iterateSectionsWithType(SHT_DYNSYM, findSection) ||
   iterateSectionsWithType(SHT_SYMTAB, findSection));

  return foundSymbol;
}

ElfFile::Symbol ElfFile::getSymbolByName(
    const char* name, std::initializer_list<uint32_t> types) const noexcept {
  Symbol foundSymbol{nullptr, nullptr};
  if (name == nullptr) {
    return foundSymbol;
  }
  const std::string_view requestedName{name};

  auto findSection = [&](const ElfShdr& section) -> bool {
    // This section has no string table associated w/ its symbols; hence we
    // can't get names for them
    if (section.sh_link == SHN_UNDEF) {
      return false;
    }

    auto findSymbols = [&](const ElfSym& sym) -> bool {
      if (sym.st_shndx == SHN_UNDEF) {
        return false; // not a definition
      }
      if (sym.st_name == 0) {
        return false; // no name for this symbol
      }
      auto linkSection = getSectionByIndex(section.sh_link);
      if (!linkSection) {
        return false;
      }
      const char* sym_name = getString(*linkSection, sym.st_name);
      if (sym_name != nullptr && requestedName == sym_name) {
        foundSymbol.first = &section;
        foundSymbol.second = &sym;
        return true;
      }

      return false;
    };

    return iterateSymbols(section, [&](const ElfSym& sym) -> bool {
      auto const elfType = ELF32_ST_TYPE(sym.st_info);
      auto const it = std::find(types.begin(), types.end(), elfType);
      return it != types.end() && findSymbols(sym);
    });
  };

  // Try the .dynsym section first if it exists, it's smaller.
  iterateSectionsWithType(SHT_DYNSYM, findSection) ||
      iterateSectionsWithType(SHT_SYMTAB, findSection);

  return foundSymbol;
}

const ElfShdr* ElfFile::getSectionContainingAddress(
    ElfAddr addr) const noexcept {
  return iterateSections([&](const ElfShdr& sh) -> bool {
    return sh.sh_type != SHT_NULL && (sh.sh_flags & SHF_ALLOC) != 0 &&
        addr >= sh.sh_addr && addr - sh.sh_addr < sh.sh_size;
  });
}

const ElfShdr* ElfFile::getSymbolSection(
    const ElfShdr& symtab, const ElfSym& symbol) const noexcept {
  if (symbol.st_shndx == SHN_UNDEF) {
    return nullptr;
  }
  if (symbol.st_shndx != SHN_XINDEX) {
    if (symbol.st_shndx >= SHN_LORESERVE) {
      return nullptr;
    }
    return getSectionByIndex(symbol.st_shndx);
  }
  if (symtab.sh_type != SHT_SYMTAB && symtab.sh_type != SHT_DYNSYM) {
    return nullptr;
  }
  if (symtab.sh_entsize != sizeof(ElfSym)) {
    return nullptr;
  }
  // Find @symtab's index from its position in the section header table,
  // rejecting a header that is not one of this file's.
  const ElfShdr* sections = getSectionByIndex(0);
  if (sections == nullptr) {
    return nullptr;
  }
  const uintptr_t sectionsAddr = reinterpret_cast<uintptr_t>(sections);
  const uintptr_t symtabAddr = reinterpret_cast<uintptr_t>(&symtab);
  if (symtabAddr < sectionsAddr ||
      (symtabAddr - sectionsAddr) % sizeof(ElfShdr) != 0) {
    return nullptr;
  }
  const size_t symtabIndex = (symtabAddr - sectionsAddr) / sizeof(ElfShdr);
  if (getSectionByIndex(symtabIndex) != &symtab) {
    return nullptr;
  }
  // The index table links back to its symbol table and holds one 32-bit
  // entry per symbol, even on 64-bit platforms.
  const ElfShdr* symndx = iterateSections([&](const ElfShdr& sh) {
    return sh.sh_type == SHT_SYMTAB_SHNDX && sh.sh_link == symtabIndex;
  });
  if (symndx == nullptr || symndx->sh_entsize != sizeof(uint32_t)) {
    return nullptr;
  }
  // Find @symbol's index by address. Integer arithmetic only: the table may
  // be under-aligned for ElfSym, so no symbol pointers are formed here.
  const auto body = getSectionBody(symtab);
  const uintptr_t base = reinterpret_cast<uintptr_t>(body.data());
  const uintptr_t symAddr = reinterpret_cast<uintptr_t>(&symbol);
  if (body.size() < sizeof(ElfSym) || symAddr < base) {
    return nullptr;
  }
  const size_t offset = symAddr - base;
  if (offset % sizeof(ElfSym) != 0 || offset > body.size() - sizeof(ElfSym)) {
    return nullptr;
  }
  const size_t symIndex = offset / sizeof(ElfSym);
  const auto table = getSectionBody(*symndx);
  size_t entryOffset;
  if (!folly::checked_mul(&entryOffset, symIndex, sizeof(uint32_t)) ||
      entryOffset > table.size() ||
      table.size() - entryOffset < sizeof(uint32_t)) {
    return nullptr;
  }
  uint32_t realIndex;
  std::memcpy(&realIndex, table.data() + entryOffset, sizeof(realIndex));
  if (realIndex == SHN_UNDEF) {
    return nullptr;
  }
  return getSectionByIndex(realIndex);
}

const char* ElfFile::getSymbolName(const Symbol& symbol) const noexcept {
  if (!symbol.first || !symbol.second) {
    return nullptr;
  }

  if (symbol.second->st_name == 0) {
    return nullptr; // symbol has no name
  }

  if (symbol.first->sh_link == SHN_UNDEF) {
    return nullptr; // symbol table has no strings
  }

  auto linkSection = getSectionByIndex(symbol.first->sh_link);
  if (!linkSection) {
    return nullptr;
  }
  return getString(*linkSection, symbol.second->st_name);
}

folly::Expected<std::span<const uint8_t>, ElfFile::FindNoteError>
ElfFile::getNoteGnuBuildId() const noexcept {
  auto filter = [](const Note& note) {
    return note.getName() == "GNU" && note.getType() == NT_GNU_BUILD_ID;
  };
  auto desc = [](auto note) { return note.getDesc(); };
  auto section = getSectionByName(".note.gnu.build-id");
  return iterateNotesInSections(section, filter).then(desc);
}

folly::Expected<ElfFile::Note, ElfFile::FindNoteError> ElfFile::findNoteByName(
    std::string_view name) const noexcept {
  auto filter = [name](const Note& note) { return note.getName() == name; };

  // If we get a success, or a data corruption error, return it.
  // otherwise iterate segments.
  auto foundMaybe = iterateNotesInSections(nullptr, filter);
  if (foundMaybe || foundMaybe.error().isDataCorruptionError()) {
    return foundMaybe;
  }

  foundMaybe = iterateNotesInSegments(nullptr, filter);
  return foundMaybe;
}

folly::Expected<ElfFile::Note, ElfFile::FindNoteError> ElfFile::findNoteByType(
    size_t type) const noexcept {
  auto filter = [type](const Note& note) {
    return note.header()->n_type == type;
  };

  // If we get a success, or a data corruption error, return it.
  // otherwise iterate segments.
  auto foundMaybe = iterateNotesInSections(nullptr, filter);
  if (foundMaybe || foundMaybe.error().isDataCorruptionError()) {
    return foundMaybe;
  }

  foundMaybe = iterateNotesInSegments(nullptr, filter);
  return foundMaybe;
}
} // namespace symbolizer
} // namespace folly

#endif // FOLLY_HAVE_ELF
