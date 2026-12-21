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

#include <folly/debugging/symbolizer/DwarfUtil.h>

#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>

#include <folly/Utility.h>
#include <folly/debugging/symbolizer/Elf.h>
#include <folly/debugging/symbolizer/detail/DwarfConstants.h>
#include <folly/lang/CheckedMath.h>
#include <folly/portability/Config.h>
#include <folly/portability/Unistd.h>

#if FOLLY_HAVE_DWARF && FOLLY_HAVE_ELF

namespace folly {
namespace symbolizer {

std::span<const uint8_t> getElfSection(const ElfFile* elf, const char* name) {
  // Tolerate null so Dwarf can be constructed without a file; callers check
  // for missing sections (and findAddress checks for a null elf).
  if (elf == nullptr) {
    return {};
  }
  const ElfShdr* elfSection = elf->getSectionByName(name);
  if (!elfSection) {
    return {};
  }
#ifdef SHF_COMPRESSED
  if (elfSection->sh_flags & SHF_COMPRESSED) {
    return {};
  }
#endif
  return elf->getSectionBody(*elfSection);
}

bool isDieReferenceForm(uint64_t form) noexcept {
  switch (form) {
    case DW_FORM_ref1:
    case DW_FORM_ref2:
    case DW_FORM_ref4:
    case DW_FORM_ref8:
    case DW_FORM_ref_udata:
    case DW_FORM_ref_addr:
      return true;
    default:
      return false;
  }
}

DwarfParseResult<std::optional<AttributeSpec>> readAttributeSpec(
    DwarfCursor& cursor) {
  const auto specOffset = cursor.offset();
  auto name = cursor.readULEB();
  if (name.hasError()) {
    return makeUnexpected(name.error());
  }
  auto form = cursor.readULEB();
  if (form.hasError()) {
    return makeUnexpected(form.error());
  }
  if (*name == 0 && *form == 0) {
    return std::optional<AttributeSpec>{};
  }
  if (*name == 0 || *form == 0) {
    return makeUnexpected(
        DwarfParseError{DwarfParseErrorCode::invalid_value, specOffset});
  }

  AttributeSpec spec{.name = *name, .form = *form};
  if (spec.form == DW_FORM_implicit_const) {
    auto implicitConst = cursor.readSLEB();
    if (implicitConst.hasError()) {
      return makeUnexpected(implicitConst.error());
    }
    spec.implicitConst = *implicitConst;
  }
  return std::optional<AttributeSpec>{spec};
}

DwarfParseResult<std::optional<DIEAbbreviation>> readAbbreviation(
    DwarfCursor& cursor) {
  auto code = cursor.readULEB();
  if (code.hasError()) {
    return makeUnexpected(code.error());
  }
  if (*code == 0) {
    return std::optional<DIEAbbreviation>{};
  }

  const auto tagOffset = cursor.offset();
  auto tag = cursor.readULEB();
  if (tag.hasError()) {
    return makeUnexpected(tag.error());
  }
  if (*tag == 0) {
    return makeUnexpected(
        DwarfParseError{DwarfParseErrorCode::invalid_value, tagOffset});
  }
  const auto childrenOffset = cursor.offset();
  auto children = cursor.read<uint8_t>();
  if (children.hasError()) {
    return makeUnexpected(children.error());
  }
  if (*children != DW_CHILDREN_no && *children != DW_CHILDREN_yes) {
    return makeUnexpected(
        DwarfParseError{DwarfParseErrorCode::invalid_value, childrenOffset});
  }

  DIEAbbreviation abbr{
      .code = *code,
      .tag = *tag,
      .hasChildren = *children == DW_CHILDREN_yes,
      .attributes = {},
  };
  const auto* attributeBegin = cursor.remaining().data();
  for (;;) {
    auto spec = readAttributeSpec(cursor);
    if (spec.hasError()) {
      return makeUnexpected(spec.error());
    }
    if (!spec->has_value()) {
      break;
    }
  }
  abbr.attributes = {
      attributeBegin,
      static_cast<size_t>(cursor.remaining().data() - attributeBegin)};
  return std::optional<DIEAbbreviation>{abbr};
}

namespace {

enum class AttributeReadMode {
  resolve,
  defer_indexed_values,
};

DwarfParseResult<std::optional<size_t>> forEachMetadataAttr(
    const CompilationUnit& cu,
    const Die& die,
    folly::FunctionRef<bool(const Attribute&)> f);

template <typename Size = size_t>
constexpr Size toErrorOffset(uint64_t offset) noexcept {
  if constexpr (sizeof(Size) < sizeof(uint64_t)) {
    if (offset > std::numeric_limits<Size>::max()) {
      return std::numeric_limits<Size>::max();
    }
  }
  return static_cast<Size>(offset);
}

DwarfParseResult<DIEAbbreviation> getAbbreviation(
    std::span<const uint8_t> debugAbbrev, uint64_t code, uint64_t offset) {
  if (offset > debugAbbrev.size()) {
    return makeUnexpected(
        DwarfParseError{
            DwarfParseErrorCode::invalid_offset, toErrorOffset(offset)});
  }

  DwarfCursor cursor(
      debugAbbrev.subspan(static_cast<size_t>(offset)),
      static_cast<size_t>(offset));
  for (;;) {
    auto abbr = readAbbreviation(cursor);
    if (abbr.hasError()) {
      return makeUnexpected(abbr.error());
    }
    if (!abbr->has_value()) {
      break;
    }
    if ((**abbr).code == code) {
      return **abbr;
    }
  }

  return makeUnexpected(
      DwarfParseError{
          DwarfParseErrorCode::invalid_value, toErrorOffset(offset)});
}

template <typename T>
DwarfParseResult<T> parseError(DwarfParseErrorCode code, uint64_t offset) {
  return makeUnexpected(DwarfParseError{code, offset});
}

DwarfParseResult<size_t> checkedMultiply(
    size_t lhs, size_t rhs, size_t offset) {
  size_t result;
  if (!folly::checked_mul(&result, lhs, rhs)) {
    return parseError<size_t>(DwarfParseErrorCode::integer_overflow, offset);
  }
  return result;
}

bool isSupportedCompilationUnitType(uint8_t unitType) {
  return unitType == DW_UT_compile || unitType == DW_UT_skeleton ||
      unitType == DW_UT_split_compile;
}

} // namespace

DwarfParseResult<CompilationUnitHeader> parseCompilationUnitHeader(
    std::span<const uint8_t> debugInfo, size_t offset) {
  if (offset > debugInfo.size()) {
    return parseError<CompilationUnitHeader>(
        DwarfParseErrorCode::invalid_offset, offset);
  }

  DwarfCursor lengthCursor(debugInfo.subspan(offset), offset);
  auto initialLength = lengthCursor.read<uint32_t>();
  if (initialLength.hasError()) {
    return makeUnexpected(initialLength.error());
  }

  CompilationUnitHeader header;
  uint64_t unitLength = *initialLength;
  if (*initialLength == std::numeric_limits<uint32_t>::max()) {
    header.is64Bit = true;
    auto extendedLength = lengthCursor.read<uint64_t>();
    if (extendedLength.hasError()) {
      return makeUnexpected(extendedLength.error());
    }
    unitLength = *extendedLength;
  } else if (*initialLength >= kDwarfReservedInitialLengthStart) {
    return parseError<CompilationUnitHeader>(
        DwarfParseErrorCode::invalid_value, offset);
  }

  const auto lengthFieldSize = lengthCursor.offset() - offset;
  if (unitLength > lengthCursor.remaining().size()) {
    return parseError<CompilationUnitHeader>(
        DwarfParseErrorCode::truncated, lengthCursor.offset());
  }
  const auto unitSize = lengthFieldSize + static_cast<size_t>(unitLength);
  if (!std::in_range<uint32_t>(unitSize)) {
    return parseError<CompilationUnitHeader>(
        DwarfParseErrorCode::integer_overflow, offset);
  }
  header.size = static_cast<uint32_t>(unitSize);

  DwarfCursor cursor(debugInfo.subspan(offset, unitSize), offset);
  auto lengthField = cursor.readBytes(lengthFieldSize);
  if (lengthField.hasError()) {
    return makeUnexpected(lengthField.error());
  }

  auto version = cursor.read<uint16_t>();
  if (version.hasError()) {
    return makeUnexpected(version.error());
  }
  if (*version < 2 || *version > 5) {
    return parseError<CompilationUnitHeader>(
        DwarfParseErrorCode::invalid_value, cursor.offset() - sizeof(*version));
  }
  header.version = *version;

  if (header.version == 5) {
    auto unitType = cursor.read<uint8_t>();
    if (unitType.hasError()) {
      return makeUnexpected(unitType.error());
    }
    if (*unitType < 1 || *unitType > 6) {
      return parseError<CompilationUnitHeader>(
          DwarfParseErrorCode::invalid_value,
          cursor.offset() - sizeof(*unitType));
    }
    header.unitType = *unitType;
    if (!isSupportedCompilationUnitType(header.unitType)) {
      header.firstDie = cursor.offset();
      return header;
    }

    auto addrSize = cursor.read<uint8_t>();
    if (addrSize.hasError()) {
      return makeUnexpected(addrSize.error());
    }
    if (*addrSize != sizeof(uintptr_t)) {
      return parseError<CompilationUnitHeader>(
          DwarfParseErrorCode::invalid_value,
          cursor.offset() - sizeof(*addrSize));
    }
    header.addrSize = *addrSize;

    auto abbrevOffset = cursor.readOffset(header.is64Bit);
    if (abbrevOffset.hasError()) {
      return makeUnexpected(abbrevOffset.error());
    }
    header.abbrevOffset = *abbrevOffset;

    if (header.unitType == DW_UT_skeleton ||
        header.unitType == DW_UT_split_compile) {
      auto dwoId = cursor.read<uint64_t>();
      if (dwoId.hasError()) {
        return makeUnexpected(dwoId.error());
      }
      header.dwoId = *dwoId;
    }
  } else {
    auto abbrevOffset = cursor.readOffset(header.is64Bit);
    if (abbrevOffset.hasError()) {
      return makeUnexpected(abbrevOffset.error());
    }
    header.abbrevOffset = *abbrevOffset;

    auto addrSize = cursor.read<uint8_t>();
    if (addrSize.hasError()) {
      return makeUnexpected(addrSize.error());
    }
    if (*addrSize != sizeof(uintptr_t)) {
      return parseError<CompilationUnitHeader>(
          DwarfParseErrorCode::invalid_value,
          cursor.offset() - sizeof(*addrSize));
    }
    header.addrSize = *addrSize;
  }

  header.firstDie = cursor.offset();
  return header;
}

DwarfParseResult<bool> findDwpCompilationUnit(
    std::span<const uint8_t> debugCuIndex,
    uint64_t dwoId,
    CompilationUnit& cu) {
  if (debugCuIndex.empty()) {
    return false;
  }

  DwarfCursor cursor(debugCuIndex);
  auto version = cursor.read<uint32_t>();
  auto numColumns = cursor.read<uint32_t>();
  auto numUnits = cursor.read<uint32_t>();
  auto numBuckets = cursor.read<uint32_t>();
  if (version.hasError()) {
    return makeUnexpected(version.error());
  }
  if (numColumns.hasError()) {
    return makeUnexpected(numColumns.error());
  }
  if (numUnits.hasError()) {
    return makeUnexpected(numUnits.error());
  }
  if (numBuckets.hasError()) {
    return makeUnexpected(numBuckets.error());
  }
  if (*version != 2 && *version != (5 << (kIsLittleEndian ? 0 : 16))) {
    return false;
  }
  const bool isVersion5 = *version != 2;

  const auto tableEntries =
      checkedMultiply(*numUnits, *numColumns, cursor.offset());
  if (tableEntries.hasError()) {
    return makeUnexpected(tableEntries.error());
  }
  const auto offsetsSize =
      checkedMultiply(*tableEntries, sizeof(uint32_t), cursor.offset());
  if (offsetsSize.hasError()) {
    return makeUnexpected(offsetsSize.error());
  }
  const auto signaturesSize =
      checkedMultiply(*numBuckets, sizeof(uint64_t), cursor.offset());
  if (signaturesSize.hasError()) {
    return makeUnexpected(signaturesSize.error());
  }
  const auto indexesSize =
      checkedMultiply(*numBuckets, sizeof(uint32_t), cursor.offset());
  if (indexesSize.hasError()) {
    return makeUnexpected(indexesSize.error());
  }
  const auto columnsSize =
      checkedMultiply(*numColumns, sizeof(uint32_t), cursor.offset());
  if (columnsSize.hasError()) {
    return makeUnexpected(columnsSize.error());
  }

  const auto signaturesOffset = cursor.offset();
  auto signatures = cursor.readBytes(*signaturesSize);
  if (signatures.hasError()) {
    return makeUnexpected(signatures.error());
  }
  const auto indexesOffset = cursor.offset();
  auto indexes = cursor.readBytes(*indexesSize);
  if (indexes.hasError()) {
    return makeUnexpected(indexes.error());
  }
  const auto columnsOffset = cursor.offset();
  auto columns = cursor.readBytes(*columnsSize);
  if (columns.hasError()) {
    return makeUnexpected(columns.error());
  }
  const auto offsetsOffset = cursor.offset();
  auto offsets = cursor.readBytes(*offsetsSize);
  if (offsets.hasError()) {
    return makeUnexpected(offsets.error());
  }

  DwarfCursor signaturesCursor(*signatures, signaturesOffset);
  DwarfCursor indexesCursor(*indexes, indexesOffset);
  uint32_t unitIndex = 0;
  for (uint32_t i = 0; i < *numBuckets; ++i) {
    auto signature = signaturesCursor.read<uint64_t>();
    auto index = indexesCursor.read<uint32_t>();
    if (signature.hasError()) {
      return makeUnexpected(signature.error());
    }
    if (index.hasError()) {
      return makeUnexpected(index.error());
    }
    if (*signature == dwoId) {
      unitIndex = *index;
      break;
    }
  }
  if (unitIndex == 0) {
    return false;
  }
  if (unitIndex > *numUnits) {
    return parseError<bool>(DwarfParseErrorCode::invalid_value, indexesOffset);
  }

  std::optional<size_t> infoSectionIndex;
  std::optional<size_t> abbrevSectionIndex;
  std::optional<size_t> strOffsetsSectionIndex;
  std::optional<size_t> rnglistsSectionIndex;
  std::optional<size_t> loclistsSectionIndex;
  DwarfCursor columnsCursor(*columns, columnsOffset);
  for (uint32_t i = 0; i < *numColumns; ++i) {
    auto section = columnsCursor.read<uint32_t>();
    if (section.hasError()) {
      return makeUnexpected(section.error());
    }
    switch (*section) {
      case DW_SECT_INFO:
        infoSectionIndex = i;
        break;
      case DW_SECT_ABBREV:
        abbrevSectionIndex = i;
        break;
      case DW_SECT_STR_OFFSETS:
        strOffsetsSectionIndex = i;
        break;
      case DW_SECT_RNGLISTS:
        rnglistsSectionIndex = i;
        break;
      case DW_SECT_LOCLISTS:
        // Version 2 indexes use this id for .debug_loc.dwo instead.
        if (isVersion5) {
          loclistsSectionIndex = i;
        }
        break;
    }
  }
  if (!infoSectionIndex || !abbrevSectionIndex || !strOffsetsSectionIndex) {
    return false;
  }

  const auto rowSize = *columnsSize;
  const auto rowOffset = static_cast<size_t>(unitIndex - 1) * rowSize;
  DwarfCursor rowCursor(
      offsets->subspan(rowOffset, rowSize), offsetsOffset + rowOffset);
  uint32_t infoOffset = 0;
  uint32_t abbrevOffset = 0;
  uint32_t strOffsetsBase = 0;
  std::optional<uint32_t> rnglistsBase;
  std::optional<uint32_t> loclistsBase;
  for (uint32_t i = 0; i < *numColumns; ++i) {
    auto value = rowCursor.read<uint32_t>();
    if (value.hasError()) {
      return makeUnexpected(value.error());
    }
    if (i == *infoSectionIndex) {
      infoOffset = *value;
    } else if (i == *abbrevSectionIndex) {
      abbrevOffset = *value;
    } else if (i == *strOffsetsSectionIndex) {
      strOffsetsBase = *value;
    } else if (rnglistsSectionIndex && i == *rnglistsSectionIndex) {
      rnglistsBase = *value;
    } else if (loclistsSectionIndex && i == *loclistsSectionIndex) {
      loclistsBase = *value;
    }
  }

  cu.offset = infoOffset;
  cu.abbrevOffset = abbrevOffset;
  cu.strOffsetsBase = strOffsetsBase;
  if (rnglistsBase) {
    cu.rnglistsBase = *rnglistsBase;
  }
  if (loclistsBase) {
    cu.loclistsBase = *loclistsBase;
  }
  return true;
}

void setDwpStrOffsetsBase(CompilationUnit& cu) {
  const uint64_t contribution = cu.strOffsetsBase.value_or(0);
  const auto strOffsets = cu.debugSections.debugStrOffsets;
  if (contribution <= strOffsets.size()) {
    const size_t offset = folly::to_narrow(contribution);
    DwarfCursor cursor(strOffsets.subspan(offset), offset);
    auto initialLength = cursor.read<uint32_t>();
    if (initialLength.hasValue()) {
      cu.strOffsetsIs64Bit =
          *initialLength == std::numeric_limits<uint32_t>::max();
    }
  }
  const uint64_t headerSize = cu.strOffsetsIs64Bit ? 16 : 8;
  uint64_t base;
  if (!folly::checked_add(&base, contribution, headerSize)) {
    base = std::numeric_limits<uint64_t>::max();
  }
  cu.strOffsetsBase = base;
}

namespace {

// The first entry after a range or location list table header starting at
// @contribution, saturating instead of wrapping on overflow.
uint64_t skipListTableHeader(uint64_t contribution, bool is64Bit) {
  const uint64_t headerSize = is64Bit ? 20 : 12;
  uint64_t base;
  if (!folly::checked_add(&base, contribution, headerSize)) {
    base = std::numeric_limits<uint64_t>::max();
  }
  return base;
}

} // namespace

void setDwpRnglistsBase(CompilationUnit& cu) {
  cu.rnglistsBase =
      skipListTableHeader(cu.rnglistsBase.value_or(0), cu.is64Bit);
}

void setDwpLoclistsBase(CompilationUnit& cu) {
  cu.loclistsBase =
      skipListTableHeader(cu.loclistsBase.value_or(0), cu.is64Bit);
}

namespace {

DwarfParseResult<bool> parseCompilationUnitMetadata(
    CompilationUnit& cu, size_t offset, bool preserveIndexedOffsets = false) {
  auto header = parseCompilationUnitHeader(cu.debugSections.debugInfo, offset);
  if (header.hasError()) {
    return makeUnexpected(header.error());
  }

  cu.offset = offset;
  cu.is64Bit = header->is64Bit;
  cu.strOffsetsIs64Bit = header->is64Bit;
  cu.size = header->size;
  cu.version = header->version;
  cu.unitType = header->unitType;
  cu.addrSize = header->addrSize;
  cu.firstDie = header->firstDie;
  cu.dwoId = header->dwoId;
  if (!preserveIndexedOffsets) {
    cu.abbrevOffset = header->abbrevOffset;
  } else if (cu.version == 5) {
    // The .dwp index locates DWARF 5 string offsets, range list and location
    // list contributions at their headers; the unit's indexed values count
    // from the first entries, so advance the bases before reading any.
    //
    // 3.1.3 Split Full Compilation Unit Entries
    // The following attributes are not part of a split full compilation unit
    // entry but instead are inherited (if present) from the corresponding
    // skeleton compilation unit: DW_AT_low_pc, DW_AT_high_pc, DW_AT_ranges,
    // DW_AT_stmt_list, DW_AT_comp_dir, DW_AT_str_offsets_base, DW_AT_addr_base
    // and DW_AT_rnglists_base.
    //
    // 7.26 String Offsets Table
    // Each set of entries in the string offsets table contained in the
    // .debug_str_offsets
    //  or .debug_str_offsets.dwo section begins with a header containing:
    //  1. unit_length (initial length)
    //     A 4-byte or 12-byte length containing the length of the set of
    //     entries for this compilation unit, not including the length field
    //     itself.
    //  2. version (uhalf)
    //     A 2-byte version identifier containing the value 5.
    //  3. padding (uhalf)
    //     Reserved to DWARF (must be zero).
    setDwpStrOffsetsBase(cu);
    // 7.28 Range List Table
    // 1. unit_length (initial length)
    //    A 4-byte or 12-byte length containing the length of the set of
    //    entries for this compilation unit, not including the length field
    //    itself.
    // 2. version (uhalf)
    //    A 2-byte version identifier containing the value 5.
    // 3. address_size (ubyte)
    //    A 1-byte unsigned integer containing the size in bytes of an
    //    address.
    // 4. segment_selector_size (ubyte)
    //    A 1-byte unsigned integer containing the size in bytes of a segment
    //    selector on the target system.
    // 5. offset_entry_count (uword)
    //    A 4-byte count of the number of offsets that follow the header.
    setDwpRnglistsBase(cu);
    // 7.29 Location List Table: the header is laid out like the range list
    // table's.
    setDwpLoclistsBase(cu);
  }
  if (!isSupportedCompilationUnitType(cu.unitType)) {
    return false;
  }

  auto dieResult = getDieAtOffset(cu, cu.firstDie);
  if (dieResult.hasError()) {
    return makeUnexpected(dieResult.error());
  }
  const auto& die = *dieResult;
  if (die.abbr.tag != DW_TAG_compile_unit &&
      die.abbr.tag != DW_TAG_skeleton_unit) {
    return false;
  }

  // Read the DW_AT_*_base attributes.
  // Attributes which use FORMs relative to these base attrs
  // will not have valid values during this first pass!
  bool typeMismatch = false;
  bool deferredPaths = false;
  auto isIndexedString = [](uint64_t form) {
    switch (form) {
      case DW_FORM_strx:
      case DW_FORM_strx1:
      case DW_FORM_strx2:
      case DW_FORM_strx3:
      case DW_FORM_strx4:
      case DW_FORM_GNU_str_index:
        return true;
      default:
        return false;
    }
  };
  auto assign = [&]<typename T>(T& target, const Attribute& attr) {
    const auto* value = std::get_if<T>(&attr.attrValue);
    if (value == nullptr) {
      typeMismatch = true;
      return false;
    }
    target = *value;
    return true;
  };
  auto assignOptional =
      [&]<typename T>(std::optional<T>& target, const Attribute& attr) {
        const auto* value = std::get_if<T>(&attr.attrValue);
        if (value == nullptr) {
          typeMismatch = true;
          return false;
        }
        target = *value;
        return true;
      };
  auto attributes = forEachMetadataAttr(cu, die, [&](const Attribute& attr) {
    switch (attr.spec.name) {
      case DW_AT_comp_dir:
        deferredPaths |= isIndexedString(attr.spec.form) &&
            !cu.strOffsetsBase.has_value() &&
            !(cu.version < 5 && cu.dwoId.has_value());
        if (!assign(cu.compDir, attr)) {
          return false;
        }
        break;
      case DW_AT_GNU_dwo_name:
      case DW_AT_dwo_name:
        deferredPaths |= isIndexedString(attr.spec.form) &&
            !cu.strOffsetsBase.has_value() &&
            !(cu.version < 5 && cu.dwoId.has_value());
        if (!assignOptional(cu.dwoName, attr)) {
          return false;
        }
        break;
      case DW_AT_addr_base:
      case DW_AT_GNU_addr_base:
        if (!assignOptional(cu.addrBase, attr)) {
          return false;
        }
        break;
      case DW_AT_GNU_ranges_base:
        if (!assignOptional(cu.rangesBase, attr)) {
          return false;
        }
        break;
      case DW_AT_loclists_base:
        if (!assignOptional(cu.loclistsBase, attr)) {
          return false;
        }
        break;
      case DW_AT_rnglists_base:
        if (!assignOptional(cu.rnglistsBase, attr)) {
          return false;
        }
        break;
      case DW_AT_str_offsets_base:
        if (!assignOptional(cu.strOffsetsBase, attr)) {
          return false;
        }
        break;
      case DW_AT_GNU_dwo_id:
        if (!assignOptional(cu.dwoId, attr)) {
          return false;
        }
        break;
    }
    return true; // continue forEachAttribute
  });
  if (attributes.hasError()) {
    return makeUnexpected(attributes.error());
  }
  if (typeMismatch) {
    return parseError<bool>(DwarfParseErrorCode::invalid_value, die.offset);
  }

  if (!deferredPaths) {
    return true;
  }
  auto paths = forEachAttribute(cu, die, [&](const Attribute& attr) {
    switch (attr.spec.name) {
      case DW_AT_comp_dir:
        return assign(cu.compDir, attr);
      case DW_AT_GNU_dwo_name:
      case DW_AT_dwo_name:
        return assignOptional(cu.dwoName, attr);
      default:
        return true;
    }
  });
  if (paths.hasError()) {
    return makeUnexpected(paths.error());
  }
  if (typeMismatch) {
    return parseError<bool>(DwarfParseErrorCode::invalid_value, die.offset);
  }

  return true;
}

} // namespace

bool parseDwpCompilationUnit(CompilationUnit& cu, uint64_t dwoId) {
  const uint64_t infoSize = cu.debugSections.debugInfo.size();
  for (uint64_t offset = cu.offset; offset < infoSize;
       offset += uint64_t{1} << 32) {
    CompilationUnit candidate = cu;
    auto result =
        parseCompilationUnitMetadata(candidate, folly::to_narrow(offset), true);
    if (result.hasValue() && *result && candidate.dwoId == dwoId) {
      cu = candidate;
      return true;
    }
  }
  return false;
}

CompilationUnits getCompilationUnits(
    ElfCacheBase* elfCache,
    const DebugSections& debugSections,
    uint64_t offset,
    bool requireSplitDwarf) {
  CompilationUnits cu;
  cu.mainCompilationUnit.debugSections = debugSections;

  if (offset > debugSections.debugInfo.size()) {
    return cu;
  }
  auto mainResult = parseCompilationUnitMetadata(
      cu.mainCompilationUnit, static_cast<size_t>(offset));
  if (mainResult.hasError() || !*mainResult) {
    // A unit whose metadata failed to parse must not contribute
    // half-collected bases to indexed-attribute interpretation.
    auto& mainCU = cu.mainCompilationUnit;
    mainCU.rangesBase.reset();
    mainCU.addrBase.reset();
    mainCU.loclistsBase.reset();
    mainCU.rnglistsBase.reset();
    mainCU.strOffsetsBase.reset();
    return cu;
  }

  if (!requireSplitDwarf || elfCache == nullptr ||
      !cu.mainCompilationUnit.dwoId.has_value() ||
      !cu.mainCompilationUnit.dwoName.has_value() ||
      cu.mainCompilationUnit.dwoName->empty()) {
    cu.mainCompilationUnit.rangesBase.reset();
    return cu;
  }

  CompilationUnit splitCU;
  // https://gcc.gnu.org/wiki/DebugFission
  // In order for the debugger to find the contribution to the .debug_addr
  // section corresponding to a particular compilation unit, the skeleton
  // DW_TAG_compile_unit entry in the .o file's .debug_info section will also
  // contain a DW_AT_addr_base attribute whose value points to the base of that
  // compilation unit's .debug_addr contribution.
  splitCU.addrBase = cu.mainCompilationUnit.addrBase;
  // The skeleton DW_TAG_compile_unit entry in the .o file’s .debug_info section
  // will contain a DW_AT_ranges_base attribute whose (relocated) value points
  // to the base of that compilation unit’s .debug_ranges contribution. All
  // values using DW_FORM_sec_offset for a DW_AT_ranges or DW_AT_start_scope
  // attribute (i.e., those attributes whose values are of class rangelistptr)
  // must be interpreted as offsets relative to the base address given by the
  // DW_AT_ranges_base attribute in the skeleton compilation unit DIE.
  splitCU.rangesBase = cu.mainCompilationUnit.rangesBase;

  // NOTE: For backwards compatibility reasons, DW_AT_GNU_ranges_base
  // applies only to DIE within dwo, but not within skeleton CU.
  if (cu.mainCompilationUnit.version <= 4) {
    cu.mainCompilationUnit.rangesBase.reset();
  }

  // Read from dwo file.
  static const size_t kPathLimit = 4 << 10; // 4KB
  ElfFile* elf = nullptr;
  {
    char path[kPathLimit];
    const auto directory = cu.mainCompilationUnit.compDir;
    const auto name = *cu.mainCompilationUnit.dwoName;
    if (directory.size() > kPathLimit - 2 ||
        name.size() > kPathLimit - 2 - directory.size()) {
      return cu;
    }
    if (!directory.empty()) {
      std::memcpy(path, directory.data(), directory.size());
    }
    path[directory.size()] = '/';
    std::memcpy(path + directory.size() + 1, name.data(), name.size());
    path[directory.size() + 1 + name.size()] = '\0';
    elf = elfCache->getFile(path).get();
  }

  // Read from dwp file if dwo file doesn't exist.
  bool useDWP = false;
  if (elf == nullptr) {
    if (debugSections.elf == nullptr) {
      return cu;
    }
    const auto* filepath = debugSections.elf->filepath();
    const auto filepathSize = std::strlen(filepath);
    if (filepathSize > kPathLimit - sizeof(".dwp")) {
      return cu;
    }
    char dwpPath[kPathLimit];
    std::memcpy(dwpPath, filepath, filepathSize);
    std::memcpy(dwpPath + filepathSize, ".dwp", sizeof(".dwp"));
    elf = elfCache->getFile(dwpPath).get();
    if (elf == nullptr) {
      return cu;
    }
    useDWP = true;
  }

  splitCU.debugSections = {
      .elf = elf,
      .debugCuIndex = getElfSection(elf, ".debug_cu_index"),
      .debugAbbrev = getElfSection(elf, ".debug_abbrev.dwo"),
      .debugAddr = cu.mainCompilationUnit.debugSections.debugAddr,
      .debugAranges = cu.mainCompilationUnit.debugSections.debugAranges,
      .debugInfo = getElfSection(elf, ".debug_info.dwo"),
      .debugLine = getElfSection(elf, ".debug_line.dwo"),
      .debugLineStr = cu.mainCompilationUnit.debugSections.debugLineStr,
      .debugLoclists = getElfSection(elf, ".debug_loclists.dwo"),
      .debugRanges = cu.mainCompilationUnit.debugSections.debugRanges,
      .debugRnglists = getElfSection(elf, ".debug_rnglists.dwo"),
      .debugStr = getElfSection(elf, ".debug_str.dwo"),
      .debugStrOffsets = getElfSection(elf, ".debug_str_offsets.dwo")};
  if (splitCU.debugSections.debugInfo.empty() ||
      splitCU.debugSections.debugAbbrev.empty() ||
      splitCU.debugSections.debugLine.empty() ||
      splitCU.debugSections.debugStr.empty()) {
    return cu;
  }

  if (useDWP) {
    auto indexResult = findDwpCompilationUnit(
        splitCU.debugSections.debugCuIndex,
        *cu.mainCompilationUnit.dwoId,
        splitCU);
    if (indexResult.hasError() || !*indexResult ||
        !parseDwpCompilationUnit(splitCU, *cu.mainCompilationUnit.dwoId)) {
      return cu;
    }
  } else {
    // Skip CUs like DW_TAG_type_unit
    bool found = false;
    for (size_t dwoOffset = 0;
         dwoOffset < splitCU.debugSections.debugInfo.size();) {
      auto splitResult = parseCompilationUnitMetadata(splitCU, dwoOffset);
      if (splitResult.hasError()) {
        return cu;
      }
      if (*splitResult) {
        found = true;
        break;
      }
      if (splitCU.size == 0 ||
          splitCU.size > splitCU.debugSections.debugInfo.size() - dwoOffset) {
        return cu;
      }
      dwoOffset += splitCU.size;
    }
    if (!found) {
      return cu;
    }
    if (!splitCU.dwoId || *splitCU.dwoId != *cu.mainCompilationUnit.dwoId) {
      return cu;
    }
    if (cu.mainCompilationUnit.version == 5) {
      splitCU.strOffsetsBase = splitCU.is64Bit ? 16 : 8;
      splitCU.rnglistsBase = splitCU.is64Bit ? 20 : 12;
      splitCU.loclistsBase = splitCU.is64Bit ? 20 : 12;
    }
  }

  cu.splitCU.emplace(splitCU);
  return cu;
}

namespace {

DwarfParseResult<std::span<const uint8_t>> getCompilationUnitBytes(
    const CompilationUnit& cu, uint64_t offset) {
  const auto debugInfo = cu.debugSections.debugInfo;
  if (cu.offset > debugInfo.size() || cu.size > debugInfo.size() - cu.offset) {
    return parseError<std::span<const uint8_t>>(
        DwarfParseErrorCode::invalid_offset, cu.offset);
  }
  const auto end = static_cast<uint64_t>(cu.offset) + cu.size;
  if (offset < cu.offset || offset > end) {
    return parseError<std::span<const uint8_t>>(
        DwarfParseErrorCode::invalid_offset, toErrorOffset(offset));
  }
  return debugInfo.subspan(
      static_cast<size_t>(offset), static_cast<size_t>(end - offset));
}

DwarfParseResult<std::span<const uint8_t>> getIndexedSectionBytes(
    std::span<const uint8_t> section,
    uint64_t base,
    uint64_t index,
    size_t entrySize,
    size_t errorOffset) {
  if (base > section.size()) {
    return parseError<std::span<const uint8_t>>(
        DwarfParseErrorCode::invalid_offset, errorOffset);
  }
  const auto remaining = section.size() - base;
  if (entrySize == 0 || entrySize > remaining ||
      index > (remaining - entrySize) / entrySize) {
    return parseError<std::span<const uint8_t>>(
        DwarfParseErrorCode::invalid_offset, errorOffset);
  }
  const auto entryOffset =
      static_cast<size_t>(base) + static_cast<size_t>(index) * entrySize;
  return section.subspan(entryOffset, entrySize);
}

DwarfParseResult<std::string_view> getStringFromSection(
    std::span<const uint8_t> section, uint64_t offset, size_t errorOffset) {
  if (offset >= section.size()) {
    return parseError<std::string_view>(
        DwarfParseErrorCode::invalid_offset, errorOffset);
  }
  DwarfCursor cursor(
      section.subspan(static_cast<size_t>(offset)),
      static_cast<size_t>(offset));
  auto value = cursor.readCString();
  if (value.hasError()) {
    return makeUnexpected(value.error());
  }
  return std::string_view(value->data(), value->size());
}

DwarfParseResult<uint64_t> addSectionOffsets(
    uint64_t base, uint64_t offset, size_t errorOffset) {
  if (offset > std::numeric_limits<uint64_t>::max() - base) {
    return parseError<uint64_t>(
        DwarfParseErrorCode::integer_overflow, errorOffset);
  }
  return base + offset;
}

DwarfParseResult<uint64_t> getIndexedOffset(
    std::span<const uint8_t> section,
    uint64_t base,
    uint64_t index,
    bool is64Bit,
    size_t errorOffset) {
  const size_t entrySize = is64Bit ? sizeof(uint64_t) : sizeof(uint32_t);
  auto entry =
      getIndexedSectionBytes(section, base, index, entrySize, errorOffset);
  if (entry.hasError()) {
    return makeUnexpected(entry.error());
  }
  const auto entryOffset =
      static_cast<size_t>(base) + static_cast<size_t>(index) * entrySize;
  DwarfCursor cursor(*entry, entryOffset);
  return cursor.readOffset(is64Bit);
}

DwarfParseResult<uint64_t> readAddress(
    DwarfCursor& cursor, uint8_t addressSize) {
  if (addressSize == sizeof(uint32_t)) {
    auto value = cursor.read<uint32_t>();
    if (value.hasError()) {
      return makeUnexpected(value.error());
    }
    return *value;
  }
  if (addressSize == sizeof(uint64_t)) {
    return cursor.read<uint64_t>();
  }
  return parseError<uint64_t>(
      DwarfParseErrorCode::invalid_value, cursor.offset());
}

DwarfParseResult<uint64_t> readIndexedAddress(
    const CompilationUnit& cu, uint64_t index, size_t errorOffset) {
  if (!cu.addrBase.has_value()) {
    return parseError<uint64_t>(
        DwarfParseErrorCode::invalid_value, errorOffset);
  }
  auto entry = getIndexedSectionBytes(
      cu.debugSections.debugAddr,
      *cu.addrBase,
      index,
      cu.addrSize,
      errorOffset);
  if (entry.hasError()) {
    return makeUnexpected(entry.error());
  }
  const auto entryOffset = static_cast<size_t>(*cu.addrBase) +
      static_cast<size_t>(index) * cu.addrSize;
  DwarfCursor cursor(*entry, entryOffset);
  return readAddress(cursor, cu.addrSize);
}

DwarfParseResult<bool> addressInRange(
    uint64_t address, uint64_t start, uint64_t end, size_t errorOffset) {
  if (end < start) {
    return parseError<bool>(DwarfParseErrorCode::invalid_value, errorOffset);
  }
  return address >= start && address < end;
}

} // namespace

DwarfParseResult<bool> isAddressInRangeList(
    const CompilationUnit& cu,
    uint64_t address,
    std::optional<uint64_t> baseAddress,
    uint64_t offset) {
  const auto readSection =
      [&](std::span<const uint8_t> section) -> DwarfParseResult<DwarfCursor> {
    if (offset > section.size()) {
      return parseError<DwarfCursor>(
          DwarfParseErrorCode::invalid_offset, toErrorOffset(offset));
    }
    const auto sectionOffset = static_cast<size_t>(offset);
    return DwarfCursor(section.subspan(sectionOffset), sectionOffset);
  };

  if (cu.version <= 4) {
    if (cu.debugSections.debugRanges.empty()) {
      return false;
    }
    auto cursorResult = readSection(cu.debugSections.debugRanges);
    if (cursorResult.hasError()) {
      return makeUnexpected(cursorResult.error());
    }
    auto cursor = *cursorResult;
    const auto maxAddress = cu.addrSize == sizeof(uint32_t)
        ? static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())
        : std::numeric_limits<uint64_t>::max();
    if (cu.addrSize != sizeof(uint32_t) && cu.addrSize != sizeof(uint64_t)) {
      return parseError<bool>(
          DwarfParseErrorCode::invalid_value, cursor.offset());
    }
    // Without a CU base, treat entries as absolute until a base selection,
    // matching LLVM's DWARFDebugRangeList::getAbsoluteRanges.
    uint64_t legacyBase = baseAddress.value_or(0);
    while (!cursor.empty()) {
      const auto entryOffset = cursor.offset();
      auto begin = readAddress(cursor, cu.addrSize);
      auto end = readAddress(cursor, cu.addrSize);
      if (begin.hasError()) {
        return makeUnexpected(begin.error());
      }
      if (end.hasError()) {
        return makeUnexpected(end.error());
      }
      if (*begin == 0 && *end == 0) {
        return false;
      }
      if (*begin == maxAddress) {
        legacyBase = *end;
        continue;
      }
      auto start = addSectionOffsets(legacyBase, *begin, entryOffset);
      auto finish = addSectionOffsets(legacyBase, *end, entryOffset);
      if (start.hasError()) {
        return makeUnexpected(start.error());
      }
      if (finish.hasError()) {
        return makeUnexpected(finish.error());
      }
      auto matches = addressInRange(address, *start, *finish, entryOffset);
      if (matches.hasError()) {
        return makeUnexpected(matches.error());
      }
      if (*matches) {
        return true;
      }
    }
    return parseError<bool>(DwarfParseErrorCode::truncated, cursor.offset());
  }

  if (cu.version != 5 || cu.debugSections.debugRnglists.empty()) {
    return false;
  }
  auto cursorResult = readSection(cu.debugSections.debugRnglists);
  if (cursorResult.hasError()) {
    return makeUnexpected(cursorResult.error());
  }
  auto cursor = *cursorResult;
  while (!cursor.empty()) {
    const auto entryOffset = cursor.offset();
    auto kind = cursor.read<uint8_t>();
    if (kind.hasError()) {
      return makeUnexpected(kind.error());
    }
    switch (*kind) {
      case DW_RLE_end_of_list:
        return false;
      case DW_RLE_base_addressx: {
        auto index = cursor.readULEB();
        if (index.hasError()) {
          return makeUnexpected(index.error());
        }
        auto value = readIndexedAddress(cu, *index, entryOffset);
        if (value.hasError()) {
          return makeUnexpected(value.error());
        }
        baseAddress = *value;
        break;
      }
      case DW_RLE_startx_endx: {
        auto startIndex = cursor.readULEB();
        auto endIndex = cursor.readULEB();
        if (startIndex.hasError()) {
          return makeUnexpected(startIndex.error());
        }
        if (endIndex.hasError()) {
          return makeUnexpected(endIndex.error());
        }
        auto start = readIndexedAddress(cu, *startIndex, entryOffset);
        auto end = readIndexedAddress(cu, *endIndex, entryOffset);
        if (start.hasError()) {
          return makeUnexpected(start.error());
        }
        if (end.hasError()) {
          return makeUnexpected(end.error());
        }
        auto matches = addressInRange(address, *start, *end, entryOffset);
        if (matches.hasError()) {
          return makeUnexpected(matches.error());
        }
        if (*matches) {
          return true;
        }
        break;
      }
      case DW_RLE_startx_length: {
        auto startIndex = cursor.readULEB();
        auto length = cursor.readULEB();
        if (startIndex.hasError()) {
          return makeUnexpected(startIndex.error());
        }
        if (length.hasError()) {
          return makeUnexpected(length.error());
        }
        auto start = readIndexedAddress(cu, *startIndex, entryOffset);
        if (start.hasError()) {
          return makeUnexpected(start.error());
        }
        auto end = addSectionOffsets(*start, *length, entryOffset);
        if (end.hasError()) {
          return makeUnexpected(end.error());
        }
        if (address >= *start && address < *end) {
          return true;
        }
        break;
      }
      case DW_RLE_offset_pair: {
        auto startOffset = cursor.readULEB();
        auto endOffset = cursor.readULEB();
        if (startOffset.hasError()) {
          return makeUnexpected(startOffset.error());
        }
        if (endOffset.hasError()) {
          return makeUnexpected(endOffset.error());
        }
        if (!baseAddress.has_value()) {
          return parseError<bool>(
              DwarfParseErrorCode::invalid_value, entryOffset);
        }
        auto start = addSectionOffsets(*baseAddress, *startOffset, entryOffset);
        auto end = addSectionOffsets(*baseAddress, *endOffset, entryOffset);
        if (start.hasError()) {
          return makeUnexpected(start.error());
        }
        if (end.hasError()) {
          return makeUnexpected(end.error());
        }
        auto matches = addressInRange(address, *start, *end, entryOffset);
        if (matches.hasError()) {
          return makeUnexpected(matches.error());
        }
        if (*matches) {
          return true;
        }
        break;
      }
      case DW_RLE_base_address: {
        auto value = readAddress(cursor, cu.addrSize);
        if (value.hasError()) {
          return makeUnexpected(value.error());
        }
        baseAddress = *value;
        break;
      }
      case DW_RLE_start_end: {
        auto start = readAddress(cursor, cu.addrSize);
        auto end = readAddress(cursor, cu.addrSize);
        if (start.hasError()) {
          return makeUnexpected(start.error());
        }
        if (end.hasError()) {
          return makeUnexpected(end.error());
        }
        auto matches = addressInRange(address, *start, *end, entryOffset);
        if (matches.hasError()) {
          return makeUnexpected(matches.error());
        }
        if (*matches) {
          return true;
        }
        break;
      }
      case DW_RLE_start_length: {
        auto start = readAddress(cursor, cu.addrSize);
        auto length = cursor.readULEB();
        if (start.hasError()) {
          return makeUnexpected(start.error());
        }
        if (length.hasError()) {
          return makeUnexpected(length.error());
        }
        auto end = addSectionOffsets(*start, *length, entryOffset);
        if (end.hasError()) {
          return makeUnexpected(end.error());
        }
        if (address >= *start && address < *end) {
          return true;
        }
        break;
      }
      default:
        return parseError<bool>(
            DwarfParseErrorCode::invalid_value, entryOffset);
    }
  }
  return parseError<bool>(DwarfParseErrorCode::truncated, cursor.offset());
}

DwarfParseResult<Die> getDieAtOffset(
    const CompilationUnit& cu, uint64_t offset) {
  const auto debugInfo = cu.debugSections.debugInfo;
  if (cu.offset > debugInfo.size() || cu.size > debugInfo.size() - cu.offset) {
    return makeUnexpected(
        DwarfParseError{DwarfParseErrorCode::invalid_offset, cu.offset});
  }
  const auto unitEnd = static_cast<uint64_t>(cu.offset) + cu.size;
  if (offset < cu.offset || offset > unitEnd || offset > debugInfo.size()) {
    return makeUnexpected(
        DwarfParseError{
            DwarfParseErrorCode::invalid_offset, toErrorOffset(offset)});
  }

  Die die;
  DwarfCursor cursor(
      debugInfo.subspan(
          static_cast<size_t>(offset), static_cast<size_t>(unitEnd - offset)),
      static_cast<size_t>(offset));
  die.offset = offset;
  die.is64Bit = cu.is64Bit;
  auto code = cursor.readULEB();
  if (code.hasError()) {
    return makeUnexpected(code.error());
  }
  die.code = *code;
  const size_t attrOffset = cursor.offset() - static_cast<size_t>(offset);
  if (attrOffset > std::numeric_limits<uint8_t>::max()) {
    return makeUnexpected(
        DwarfParseError{
            DwarfParseErrorCode::integer_overflow, cursor.offset()});
  }
  die.attrOffset = static_cast<uint8_t>(attrOffset);
  if (die.code == 0) {
    return die;
  }

  if (!cu.abbrCache.empty() && die.code <= cu.abbrCache.size() &&
      cu.abbrCache[die.code - 1].code == die.code) {
    die.abbr = cu.abbrCache[die.code - 1];
    return die;
  }
  auto abbr = getAbbreviation(
      cu.debugSections.debugAbbrev, die.code, cu.abbrevOffset.value_or(0));
  if (abbr.hasError()) {
    return makeUnexpected(abbr.error());
  }
  die.abbr = *abbr;

  return die;
}

namespace {

DwarfParseResult<Attribute> readAttributeImpl(
    const CompilationUnit& cu,
    const Die& die,
    AttributeSpec spec,
    DwarfCursor& info,
    AttributeReadMode mode) {
  // DWARF 5 introduces new FORMs whose values are relative to some base
  // attrs: DW_AT_str_offsets_base, DW_AT_rnglists_base, DW_AT_addr_base.
  // Debug Fission DWARF 4 uses GNU DW_AT_GNU_ranges_base &
  // DW_AT_GNU_addr_base.
  //
  // The order in which attributes appear in a CU is not defined.
  // The DW_AT_*_base attrs may appear after attributes that need them.
  // The DW_AT_*_base attrs are CU specific; so we read them just after
  // reading the CU header. During this first pass return empty values
  // when encountering a FORM that depends on DW_AT_*_base; once resolving,
  // a missing base is an error.
  auto makeValue =
      [&](DwarfAttributeValue value) -> DwarfParseResult<Attribute> {
    return Attribute{spec, die, value};
  };
  auto makeNumeric = [&](auto result) -> DwarfParseResult<Attribute> {
    if (result.hasError()) {
      return makeUnexpected(result.error());
    }
    return makeValue(uint64_t{*result});
  };
  auto makeBlock = [&](auto length) -> DwarfParseResult<Attribute> {
    if (length.hasError()) {
      return makeUnexpected(length.error());
    }
    using Length = std::remove_cvref_t<decltype(*length)>;
    if constexpr (sizeof(Length) > sizeof(size_t)) {
      if (*length > std::numeric_limits<size_t>::max()) {
        return parseError<Attribute>(
            DwarfParseErrorCode::integer_overflow, info.offset());
      }
    }
    auto value = info.readBytes(static_cast<size_t>(*length));
    if (value.hasError()) {
      return makeUnexpected(value.error());
    }
    return makeValue(*value);
  };
  auto makeString = [&](DwarfParseResult<std::string_view> value)
      -> DwarfParseResult<Attribute> {
    if (value.hasError()) {
      return makeUnexpected(value.error());
    }
    return makeValue(*value);
  };
  auto readSectionString =
      [&](std::span<const uint8_t> section) -> DwarfParseResult<Attribute> {
    const auto valueOffset = info.offset();
    auto offset = info.readOffset(die.is64Bit);
    if (offset.hasError()) {
      return makeUnexpected(offset.error());
    }
    return makeString(getStringFromSection(section, *offset, valueOffset));
  };
  auto getStringUsingOffsetTable =
      [&](uint64_t index) -> DwarfParseResult<std::string_view> {
    if (!cu.strOffsetsBase.has_value() &&
        !(cu.version < 5 && cu.dwoId.has_value())) {
      if (mode == AttributeReadMode::defer_indexed_values) {
        return std::string_view();
      }
      return parseError<std::string_view>(
          DwarfParseErrorCode::invalid_value, info.offset());
    }
    // DWARF 5: 7.26 String Offsets Table
    // The DW_AT_str_offsets_base attribute points to the first entry
    // following the header. The entries are indexed sequentially from
    // this base entry, starting from 0. For DWARF 4 version DWO files,
    // the value of DW_AT_str_offsets_base is implicitly zero.
    auto strOffset = getIndexedOffset(
        cu.debugSections.debugStrOffsets,
        cu.strOffsetsBase.value_or(0),
        index,
        cu.strOffsetsIs64Bit,
        info.offset());
    if (strOffset.hasError()) {
      return makeUnexpected(strOffset.error());
    }
    return getStringFromSection(
        cu.debugSections.debugStr, *strOffset, info.offset());
  };

  auto readDebugAddr = [&](uint64_t index) -> DwarfParseResult<uint64_t> {
    if (mode == AttributeReadMode::defer_indexed_values) {
      return uint64_t{0};
    }
    // DWARF 5: 7.27 Address Table
    // The DW_AT_addr_base attribute points to the first entry following
    // the header. The entries are indexed sequentially from this base
    // entry, starting from 0.
    return readIndexedAddress(cu, index, info.offset());
  };

  while (spec.form == DW_FORM_indirect) {
    auto form = info.readULEB();
    if (form.hasError()) {
      return makeUnexpected(form.error());
    }
    spec.form = *form;
  }

  switch (spec.form) {
    case DW_FORM_addr:
      return makeNumeric(info.read<uintptr_t>());
    case DW_FORM_block1:
      return makeBlock(info.read<uint8_t>());
    case DW_FORM_block2:
      return makeBlock(info.read<uint16_t>());
    case DW_FORM_block4:
      return makeBlock(info.read<uint32_t>());
    case DW_FORM_block:
      [[fallthrough]];
    case DW_FORM_exprloc:
      return makeBlock(info.readULEB());
    case DW_FORM_data1:
      [[fallthrough]];
    case DW_FORM_ref1:
      return makeNumeric(info.read<uint8_t>());
    case DW_FORM_data2:
      [[fallthrough]];
    case DW_FORM_ref2:
      return makeNumeric(info.read<uint16_t>());
    case DW_FORM_data4:
      [[fallthrough]];
    case DW_FORM_ref4:
      return makeNumeric(info.read<uint32_t>());
    case DW_FORM_data8:
      [[fallthrough]];
    case DW_FORM_ref8:
      [[fallthrough]];
    case DW_FORM_ref_sig8:
      return makeNumeric(info.read<uint64_t>());
    case DW_FORM_sdata: {
      auto value = info.readSLEB();
      if (value.hasError()) {
        return makeUnexpected(value.error());
      }
      return makeValue(to_unsigned(*value));
    }
    case DW_FORM_udata:
      [[fallthrough]];
    case DW_FORM_ref_udata:
      return makeNumeric(info.readULEB());
    case DW_FORM_flag:
      return makeNumeric(info.read<uint8_t>());
    case DW_FORM_flag_present:
      return makeValue(uint64_t{1});
    case DW_FORM_sec_offset:
      [[fallthrough]];
    case DW_FORM_ref_addr:
      return makeNumeric(info.readOffset(die.is64Bit));
    case DW_FORM_string: {
      auto value = info.readCString();
      if (value.hasError()) {
        return makeUnexpected(value.error());
      }
      return makeValue(std::string_view(value->data(), value->size()));
    }
    case DW_FORM_strp:
      return readSectionString(cu.debugSections.debugStr);

    // DWARF 5:
    case DW_FORM_implicit_const: // form is explicitly specified
      // For attributes with this form, the attribute specification
      // contains a third part, which is a signed LEB128 number. The value
      // of this number is used as the value of the attribute, and no
      // value is stored in the .debug_info section.
      return makeValue(to_unsigned(spec.implicitConst));

    case DW_FORM_addrx:
    case DW_FORM_GNU_addr_index: {
      auto index = info.readULEB();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeNumeric(readDebugAddr(*index));
    }
    case DW_FORM_addrx1: {
      auto index = info.readU64<1>();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeNumeric(readDebugAddr(*index));
    }
    case DW_FORM_addrx2: {
      auto index = info.readU64<2>();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeNumeric(readDebugAddr(*index));
    }
    case DW_FORM_addrx3: {
      auto index = info.readU64<3>();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeNumeric(readDebugAddr(*index));
    }
    case DW_FORM_addrx4: {
      auto index = info.readU64<4>();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeNumeric(readDebugAddr(*index));
    }

    case DW_FORM_line_strp:
      return readSectionString(cu.debugSections.debugLineStr);

    case DW_FORM_strx: {
      auto index = info.readULEB();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeString(getStringUsingOffsetTable(*index));
    }
    case DW_FORM_strx1: {
      auto index = info.readU64<1>();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeString(getStringUsingOffsetTable(*index));
    }
    case DW_FORM_strx2: {
      auto index = info.readU64<2>();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeString(getStringUsingOffsetTable(*index));
    }
    case DW_FORM_strx3: {
      auto index = info.readU64<3>();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeString(getStringUsingOffsetTable(*index));
    }
    case DW_FORM_strx4: {
      auto index = info.readU64<4>();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeString(getStringUsingOffsetTable(*index));
    }

    case DW_FORM_GNU_str_index: {
      auto index = info.readULEB();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      return makeString(getStringUsingOffsetTable(*index));
    }

    case DW_FORM_rnglistx: {
      auto index = info.readULEB();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      if (!cu.rnglistsBase.has_value()) {
        if (mode == AttributeReadMode::defer_indexed_values) {
          return makeValue(uint64_t{0});
        }
        return parseError<Attribute>(
            DwarfParseErrorCode::invalid_value, info.offset());
      }
      auto offset = getIndexedOffset(
          cu.debugSections.debugRnglists,
          *cu.rnglistsBase,
          *index,
          cu.is64Bit,
          info.offset());
      if (offset.hasError()) {
        return makeUnexpected(offset.error());
      }
      return makeNumeric(
          addSectionOffsets(*cu.rnglistsBase, *offset, info.offset()));
    }

    case DW_FORM_loclistx: {
      auto index = info.readULEB();
      if (index.hasError()) {
        return makeUnexpected(index.error());
      }
      if (!cu.loclistsBase.has_value()) {
        if (mode == AttributeReadMode::defer_indexed_values) {
          return makeValue(uint64_t{0});
        }
        return parseError<Attribute>(
            DwarfParseErrorCode::invalid_value, info.offset());
      }
      auto offset = getIndexedOffset(
          cu.debugSections.debugLoclists,
          *cu.loclistsBase,
          *index,
          cu.is64Bit,
          info.offset());
      if (offset.hasError()) {
        return makeUnexpected(offset.error());
      }
      return makeNumeric(
          addSectionOffsets(*cu.loclistsBase, *offset, info.offset()));
    }

    case DW_FORM_data16: {
      auto value = info.readBytes(16);
      if (value.hasError()) {
        return makeUnexpected(value.error());
      }
      return makeValue(*value);
    }

    case DW_FORM_ref_sup4:
    case DW_FORM_ref_sup8:
    case DW_FORM_strp_sup:
    default:
      return parseError<Attribute>(
          DwarfParseErrorCode::invalid_value, info.offset());
  }
}

/*
 * Iterate over all attributes of the given DIE, calling the given
 * callable for each. Iteration is stopped early if any of the calls
 * return false.
 */
DwarfParseResult<std::optional<size_t>> forEachAttributeImpl(
    const CompilationUnit& cu,
    const Die& die,
    folly::FunctionRef<bool(const Attribute&)> f,
    AttributeReadMode mode) {
  auto valuesBytes = getCompilationUnitBytes(cu, die.offset);
  if (valuesBytes.hasError()) {
    return makeUnexpected(valuesBytes.error());
  }
  if (die.attrOffset > valuesBytes->size()) {
    return parseError<std::optional<size_t>>(
        DwarfParseErrorCode::invalid_offset, die.offset);
  }

  DwarfCursor attrs(die.abbr.attributes);
  DwarfCursor values(
      valuesBytes->subspan(die.attrOffset), die.offset + die.attrOffset);
  for (;;) {
    auto spec = readAttributeSpec(attrs);
    if (spec.hasError()) {
      return makeUnexpected(spec.error());
    }
    if (!spec->has_value()) {
      break;
    }
    auto attr = readAttributeImpl(cu, die, **spec, values, mode);
    if (attr.hasError()) {
      return makeUnexpected(attr.error());
    }
    if (!f(*attr)) {
      return std::optional<size_t>{};
    }
  }
  return std::optional<size_t>{values.offset()};
}

DwarfParseResult<std::optional<size_t>> forEachMetadataAttr(
    const CompilationUnit& cu,
    const Die& die,
    folly::FunctionRef<bool(const Attribute&)> f) {
  return forEachAttributeImpl(
      cu, die, f, AttributeReadMode::defer_indexed_values);
}

} // namespace

DwarfParseResult<Attribute> readAttribute(
    const CompilationUnit& cu,
    const Die& die,
    AttributeSpec spec,
    DwarfCursor& info) {
  return readAttributeImpl(cu, die, spec, info, AttributeReadMode::resolve);
}

DwarfParseResult<std::optional<size_t>> forEachAttribute(
    const CompilationUnit& cu,
    const Die& die,
    folly::FunctionRef<bool(const Attribute&)> f) {
  return forEachAttributeImpl(cu, die, f, AttributeReadMode::resolve);
}

DwarfParseResult<std::string_view> getFunctionNameFromDie(
    const CompilationUnit& srcu, const Die& die) {
  std::string_view name;
  bool typeMismatch = false;
  auto iteration = forEachAttribute(srcu, die, [&](const Attribute& attr) {
    switch (attr.spec.name) {
      case DW_AT_linkage_name: {
        const auto* value = std::get_if<std::string_view>(&attr.attrValue);
        if (value == nullptr) {
          typeMismatch = true;
          return false;
        }
        name = *value;
        break;
      }
      case DW_AT_name:
        // NOTE: when DW_AT_linkage_name and DW_AT_name match, dwarf
        // emitters omit DW_AT_linkage_name (to save space). If present
        // DW_AT_linkage_name should always be preferred (mangled C++ name
        // vs just the function name).
        if (name.empty()) {
          const auto* value = std::get_if<std::string_view>(&attr.attrValue);
          if (value == nullptr) {
            typeMismatch = true;
            return false;
          }
          name = *value;
        }
        break;
    }
    return true; // continue forEachAttribute
  });
  if (iteration.hasError()) {
    return makeUnexpected(iteration.error());
  }
  if (typeMismatch) {
    return parseError<std::string_view>(
        DwarfParseErrorCode::invalid_value, die.offset);
  }
  return name;
}

std::string_view getFunctionName(
    const CompilationUnit& srcu, uint64_t dieOffset) {
  auto declDie = getDieAtOffset(srcu, dieOffset);
  if (declDie.hasError()) {
    return {};
  }
  auto name = getFunctionNameFromDie(srcu, *declDie);
  if (name.hasError()) {
    return {};
  }
  if (!name->empty()) {
    return *name;
  }
  auto definition = findDefinitionDie(srcu, *declDie);
  if (definition.hasError()) {
    return {};
  }
  auto definitionName = getFunctionNameFromDie(srcu, *definition);
  return definitionName.hasValue() ? *definitionName : std::string_view{};
}

DwarfParseResult<Die> findDefinitionDie(
    const CompilationUnit& cu, const Die& die) {
  // Find the real definition instead of declaration.
  // DW_AT_specification: Incomplete, non-defining, or separate declaration
  // corresponding to a declaration.
  //
  // The attribute is a reference. Most reference forms (DW_FORM_ref1,
  // DW_FORM_ref2, DW_FORM_ref4, DW_FORM_ref8, DW_FORM_ref_udata) are
  // offsets from the first byte of the compilation unit header.
  // DW_FORM_ref_addr is an offset from the first byte of the .debug_info
  // section, so it must not be offset by cu.offset. This lookup stays
  // within one CU: a ref_addr outside it, including a cross-CU reference
  // (unlike DW_AT_abstract_origin in DwarfImpl, which can switch CUs),
  // reports invalid_offset.
  uint64_t offset = 0;
  bool isRefAddr = false;
  bool found = false;
  bool typeMismatch = false;
  auto iteration = forEachAttribute(cu, die, [&](const Attribute& attr) {
    if (attr.spec.name == DW_AT_specification) {
      const auto* value = std::get_if<uint64_t>(&attr.attrValue);
      if (value == nullptr) {
        typeMismatch = true;
        return false;
      }
      offset = *value;
      isRefAddr = attr.spec.form == DW_FORM_ref_addr;
      found = true;
      return false;
    }
    return true;
  });
  if (iteration.hasError()) {
    return makeUnexpected(iteration.error());
  }
  if (typeMismatch) {
    return makeUnexpected(
        DwarfParseError{DwarfParseErrorCode::invalid_value, die.offset});
  }
  if (!found) {
    return die;
  }
  if (isRefAddr) {
    if (offset < cu.offset || offset - cu.offset > cu.size ||
        offset > cu.debugSections.debugInfo.size()) {
      return makeUnexpected(
          DwarfParseError{DwarfParseErrorCode::invalid_offset, die.offset});
    }
    return getDieAtOffset(cu, offset);
  }
  if (offset > cu.size) {
    return makeUnexpected(
        DwarfParseError{DwarfParseErrorCode::invalid_offset, die.offset});
  }
  return getDieAtOffset(cu, cu.offset + offset);
}

} // namespace symbolizer
} // namespace folly

#endif // FOLLY_HAVE_DWARF
