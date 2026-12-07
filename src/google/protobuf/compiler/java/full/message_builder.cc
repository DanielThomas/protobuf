// Protocol Buffers - Google's data interchange format
// Copyright 2008 Google Inc.  All rights reserved.
//
// Use of this source code is governed by a BSD-style
// license that can be found in the LICENSE file or at
// https://developers.google.com/open-source/licenses/bsd

// Author: dweis@google.com (Daniel Weis)
//  Based on original Protocol Buffers design by
//  Sanjay Ghemawat, Jeff Dean, and others.

#include "google/protobuf/compiler/java/full/message_builder.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/log/absl_check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/compiler/code_generator_lite.h"
#include "google/protobuf/compiler/java/context.h"
#include "google/protobuf/compiler/java/doc_comment.h"
#include "google/protobuf/compiler/java/field_common.h"
#include "google/protobuf/compiler/java/generator_common.h"
#include "google/protobuf/compiler/java/helpers.h"
#include "google/protobuf/compiler/java/full/enum.h"
#include "google/protobuf/compiler/java/full/extension.h"
#include "google/protobuf/compiler/java/full/field_generator.h"
#include "google/protobuf/compiler/java/full/make_field_gens.h"
#include "google/protobuf/compiler/java/full/oneof_generator.h"
#include "google/protobuf/compiler/java/name_resolver.h"
#include "google/protobuf/descriptor.pb.h"
#include "google/protobuf/io/printer.h"
#include "google/protobuf/io/zero_copy_stream_impl_lite.h"
#include "google/protobuf/wire_format.h"
#include "google/protobuf/wire_format_lite.h"

// Must be last.
#include "google/protobuf/port_def.inc"

namespace google {
namespace protobuf {
namespace compiler {
namespace java {

using internal::WireFormat;
using internal::WireFormatLite;

namespace {

// The maximum number of merging code snippets generated per method.
// If a message has more fields/oneofs than this threshold, the mergeFrom
// method is split into smaller subfunctions to ensure that Java can compile
// and optimize them.
constexpr int kMergeMethodSplitThreshold = 32;

// Represents a contiguous chunk of field/oneof merging code snippets
// that will be generated together in a single subfunction.
struct MergeCodeChunk {
  int start_index;
  int size;
  std::string method_suffix;
};

std::string MapValueImmutableClassdName(const Descriptor* descriptor,
                                        ClassNameResolver* name_resolver) {
  const FieldDescriptor* value_field = descriptor->map_value();
  ABSL_CHECK_EQ(FieldDescriptor::TYPE_MESSAGE, value_field->type());
  return name_resolver->GetImmutableClassName(value_field->message_type());
}
// Whether a Builder for the type can hold state its message doesn't: the field
// builders it retains for message-valued oneof alternatives, or the Builders of
// message extensions, directly or through singular message fields.
bool CanRetainBuilderState(const Descriptor* descriptor,
                           std::vector<const Descriptor*>& visited) {
  if (std::find(visited.begin(), visited.end(), descriptor) != visited.end()) {
    return false;
  }
  visited.push_back(descriptor);
  if (descriptor->extension_range_count() > 0) return true;
  for (int i = 0; i < descriptor->field_count(); ++i) {
    const FieldDescriptor* field = descriptor->field(i);
    if (field->message_type() == nullptr || field->is_repeated()) continue;
    if (field->real_containing_oneof() != nullptr ||
        CanRetainBuilderState(field->message_type(), visited)) {
      return true;
    }
  }
  return false;
}

// Whether a later occurrence of the field hands over to the Builder, as a
// serializer writes it at most once.
bool HandsOver(const FieldDescriptor* field) {
  return field->real_containing_oneof() != nullptr ||
         (GetJavaType(field) == JAVATYPE_MESSAGE && !field->is_repeated());
}

// Whether a oneof alternative is parsed into a message, whose Builder holds no
// more than it.
bool IsParsedAlternative(const FieldDescriptor* field) {
  std::vector<const Descriptor*> visited;
  return field->real_containing_oneof() != nullptr &&
         GetJavaType(field) == JAVATYPE_MESSAGE &&
         !CanRetainBuilderState(field->message_type(), visited);
}

// HotSpot doesn't compile methods larger than this.
constexpr int kHugeMethodLimit = 8000;

// The bytes of javac's switch on the tag: a tableswitch when javac's cost model
// prefers it to a lookupswitch, with up to 3 bytes of alignment.
int SwitchSize(const Descriptor* descriptor) {
  std::vector<int64_t> tags = {0};
  for (int i = 0; i < descriptor->field_count(); ++i) {
    const FieldDescriptor* field = descriptor->field(i);
    tags.push_back(static_cast<int32_t>(WireFormatLite::MakeTag(
        field->number(), WireFormat::WireTypeForFieldType(field->type()))));
    if (field->is_packable()) {
      tags.push_back(static_cast<int32_t>(WireFormatLite::MakeTag(
          field->number(), WireFormatLite::WIRETYPE_LENGTH_DELIMITED)));
    }
  }
  int64_t range = *std::max_element(tags.begin(), tags.end()) -
                  *std::min_element(tags.begin(), tags.end()) + 1;
  int64_t labels = tags.size();
  return 4 + range + 3 * 3 <= 3 + 2 * labels + 3 * labels ? 16 + 4 * range
                                                          : 12 + 8 * labels;
}

// The most bytes a field's local, case and publishing take, measured with javac
// 8, 17 and 25 at each bit and local position within 256 slots.
int FieldSize(const FieldDescriptor* field) {
  JavaType type = GetJavaType(field);
  bool closed_enum = type == JAVATYPE_ENUM && !SupportUnknownEnumValue(field);
  bool group = GetType(field) == FieldDescriptor::TYPE_GROUP;
  if (field->is_map()) {
    const FieldDescriptor* value = field->message_type()->map_value();
    return GetJavaType(value) == JAVATYPE_ENUM && !SupportUnknownEnumValue(value)
               ? 149
               : 101;
  }
  if (field->is_repeated()) {
    return type == JAVATYPE_MESSAGE  ? (group ? 133 : 144)
           : type == JAVATYPE_STRING ? 67
           : type == JAVATYPE_BYTES  ? 76
           : closed_enum             ? 236
                                     : 168;
  }
  if (field->real_containing_oneof() != nullptr) {
    return type == JAVATYPE_MESSAGE ? 34 : closed_enum ? 135 : 103;
  }
  if (type == JAVATYPE_MESSAGE) return group ? 90 : 102;
  if (closed_enum) return 89;
  return (field->has_presence() ? 45 : 37) + (type == JAVATYPE_BYTES ? 2 : 0) +
         (field->has_default_value() ? 3 : 0);
}

// Whether the static parser is within the JIT's limit, by a conservative
// estimate. Its locals must fit in 256 slots, beyond which their accesses
// widen.
bool StaticParserFits(const Descriptor* descriptor) {
  // The method's own code, and each bit field's local, publishing and copy.
  int size = 146 + 40 * ((descriptor->field_count() + 31) / 32) +
             SwitchSize(descriptor);
  // Parameters, result, unknown fields, failure, loop state, pending tag,
  // Builder, the largest case's temporaries, bit fields, and oneof values and
  // cases.
  int slots = 17 + (descriptor->field_count() + 31) / 32 +
              2 * descriptor->real_oneof_decl_count();
  bool hands_over = false, maps = false, messages = false;
  int copied = 0;
  for (int i = 0; i < descriptor->field_count(); ++i) {
    const FieldDescriptor* field = descriptor->field(i);
    JavaType type = GetJavaType(field);
    size += FieldSize(field);
    hands_over |= HandsOver(field);
    maps |= field->is_map();
    messages |= type == JAVATYPE_MESSAGE;
    if (field->real_containing_oneof() == nullptr) {
      ++copied;
      slots += (type == JAVATYPE_MESSAGE && !field->is_map()) ||
                       (!field->is_repeated() &&
                        (type == JAVATYPE_LONG || type == JAVATYPE_DOUBLE))
                   ? 2
                   : 1;
    }
  }
  // The handover, which copies each field outside a oneof to the Builder.
  if (hands_over) size += 100 + 7 * copied;
  if (maps) size += 40;
  // Forced field builders hand message fields to the Builder.
  if (messages) size += 25;
  for (int i = 0; i < descriptor->real_oneof_decl_count(); ++i) {
    const OneofDescriptor* oneof = descriptor->real_oneof_decl(i);
    size += 120;
    for (int j = 0; j < oneof->field_count(); ++j) {
      // The case its message alternatives share.
      if (GetJavaType(oneof->field(j)) == JAVATYPE_MESSAGE) {
        size += 100;
        break;
      }
    }
  }
  return size <= kHugeMethodLimit && slots <= 256;
}

// Whether a oneof alternative whose Builder can hold state its message doesn't
// is parsed by its static parser, if its generated code has one, which returns
// its Builder if it had to use one.
bool IsHostedAlternative(const FieldDescriptor* field) {
  return field->real_containing_oneof() != nullptr &&
         GetJavaType(field) == JAVATYPE_MESSAGE &&
         GetType(field) != FieldDescriptor::TYPE_GROUP &&
         !IsParsedAlternative(field) &&
         StaticParserFits(field->containing_type());
}

// The oneof alternatives of a kind that share a case in the static parser.
struct SharedCase {
  const OneofDescriptor* oneof;
  bool hosted;
  bool group;
  bool operator==(const SharedCase& other) const {
    return oneof == other.oneof && hosted == other.hosted &&
           group == other.group;
  }
};

// Whether the static parser parses the oneof alternative in a case it shares
// with the oneof's other message alternatives.
bool IsSharedAlternative(const FieldDescriptor* field) {
  return IsParsedAlternative(field) || IsHostedAlternative(field);
}

bool HasMessageFields(const Descriptor* descriptor) {
  for (int i = 0; i < descriptor->field_count(); ++i) {
    if (GetJavaType(descriptor->field(i)) == JAVATYPE_MESSAGE) return true;
  }
  return false;
}

// Whether input can repeat a field a serializer writes once, which the Builder
// then parses.
bool HasPendingField(const Descriptor* descriptor) {
  for (int i = 0; i < descriptor->field_count(); ++i) {
    if (HandsOver(descriptor->field(i))) return true;
  }
  return false;
}

}  // namespace

bool RetainsParsedAlternatives(const Descriptor* descriptor) {
  for (int i = 0; i < descriptor->field_count(); ++i) {
    const FieldDescriptor* field = descriptor->field(i);
    if (IsParsedAlternative(field) || IsHostedAlternative(field)) return true;
  }
  return false;
}

bool HasHostedStaticParser(const Descriptor* descriptor,
                           const Context* context) {
  std::vector<const Descriptor*> visited;
  return HasStaticParser(descriptor, context) &&
         CanRetainBuilderState(descriptor, visited);
}

bool HasStaticParser(const Descriptor* descriptor, const Context* context) {
  if (!context->HasGeneratedMethods(descriptor) ||
      descriptor->extension_range_count() > 0) {
    return false;
  }
  for (int i = 0; i < descriptor->field_count(); ++i) {
    const FieldDescriptor* field = descriptor->field(i);
    // Outside OSS, packed fields may use bulk decoders, which are Builder
    // methods.
    if (!google::protobuf::internal::IsOss() && field->is_packable()) {
      return false;
    }
  }
  return StaticParserFits(descriptor);
}

MessageBuilderGenerator::MessageBuilderGenerator(
    const Descriptor* descriptor, Context* context,
    const absl::btree_map<int, std::unique_ptr<OneofGenerator>>&
        oneof_generators)
    : descriptor_(descriptor),
      context_(context),
      name_resolver_(context->GetNameResolver()),
      field_generators_(MakeImmutableFieldGenerators(descriptor, context_)),
      oneof_generators_(oneof_generators) {
  ABSL_CHECK(HasDescriptorMethods(descriptor->file(), context->EnforceLite()))
      << "Generator factory error: A non-lite message generator is used to "
         "generate lite messages.";
}

MessageBuilderGenerator::~MessageBuilderGenerator() = default;

void MessageBuilderGenerator::Generate(io::Printer* printer) {
  WriteMessageDocComment(printer, descriptor_, context_->options());
  if (descriptor_->extension_range_count() > 0) {
    printer->Print(
        "public static final class Builder extends\n"
        "    com.google.protobuf.GeneratedMessage.ExtendableBuilder<\n"
        "      $classname$, Builder> implements\n"
        "    $extra_interfaces$\n"
        "    $classname$OrBuilder {\n",
        "classname", name_resolver_->GetImmutableClassName(descriptor_),
        "extra_interfaces", ExtraBuilderInterfaces(descriptor_));
  } else {
    printer->Print(
        "public static final class Builder extends\n"
        "    com.google.protobuf.GeneratedMessage.Builder<Builder> "
        "implements\n"
        "    $extra_interfaces$\n"
        "    $classname$OrBuilder {\n",
        "classname", name_resolver_->GetImmutableClassName(descriptor_),
        "extra_interfaces", ExtraBuilderInterfaces(descriptor_));
  }
  printer->Indent();

  GenerateDescriptorMethods(printer);
  GenerateCommonBuilderMethods(printer);

  if (context_->HasGeneratedMethods(descriptor_)) {
    GenerateIsInitialized(printer);
    GenerateBuilderParsingMethods(printer);
  }

  // oneof
  for (const auto& kv : oneof_generators_) {
    kv.second->GenerateCommonBuilderMethods(printer);
  }

  // Integers for bit fields.
  int totalInts = (descriptor_->field_count() + 31) / 32;
  for (int i = 0; i < totalInts; i++) {
    printer->Print("private int $bit_field_name$;\n", "bit_field_name",
                   GetBitFieldName(i));
  }

  for (int i = 0; i < descriptor_->field_count(); i++) {
    printer->Print("\n");
    auto vars = printer->WithVars(ParsingCallVars(descriptor_->field(i), false));
    field_generators_.get(descriptor_->field(i))
        .GenerateBuilderMembers(printer);
  }

  if (HasStaticParser(descriptor_, context_)) {
    GenerateStaticParser(printer);
    GenerateHandOverMethods(printer);
  }

  printer->Print(
      "\n"
      "// @@protoc_insertion_point(builder_scope:$full_name$)\n",
      "full_name", descriptor_->full_name());

  printer->Outdent();
  printer->Print("}\n");
}

// ===================================================================

void MessageBuilderGenerator::GenerateDescriptorMethods(io::Printer* printer) {
  if (!descriptor_->options().no_standard_descriptor_accessor()) {
    printer->Print(
        "public static final com.google.protobuf.Descriptors.Descriptor\n"
        "    getDescriptor() {\n"
        "  return $fileclass$.internal_$identifier$_descriptor;\n"
        "}\n"
        "\n",
        "fileclass", name_resolver_->GetImmutableClassName(descriptor_->file()),
        "identifier", UniqueFileScopeIdentifier(descriptor_));
  }
  std::vector<const FieldDescriptor*> map_fields;
  for (int i = 0; i < descriptor_->field_count(); i++) {
    const FieldDescriptor* field = descriptor_->field(i);
    if (GetJavaType(field) == JAVATYPE_MESSAGE &&
        IsMapEntry(field->message_type())) {
      map_fields.push_back(field);
    }
  }
  if (!map_fields.empty()) {
    printer->Print(
        "@SuppressWarnings({\"rawtypes\"})\n"
        "protected com.google.protobuf.MapFieldReflectionAccessor "
        "internalGetMapFieldReflection(\n"
        "    int number) {\n"
        "  switch (number) {\n");
    printer->Indent();
    printer->Indent();
    for (const FieldDescriptor* field : map_fields) {
      const FieldGeneratorInfo* info = context_->GetFieldGeneratorInfo(field);
      printer->Print(
          "case $number$:\n"
          "  return internalGet$capitalized_name$();\n",
          "number", absl::StrCat(field->number()), "capitalized_name",
          info->capitalized_name);
    }
    printer->Print(
        "default:\n"
        "  throw new RuntimeException(\n"
        "      \"Invalid map field number: \" + number);\n");
    printer->Outdent();
    printer->Outdent();
    printer->Print(
        "  }\n"
        "}\n");
    printer->Print(
        "@SuppressWarnings({\"rawtypes\"})\n"
        "protected com.google.protobuf.MapFieldReflectionAccessor "
        "internalGetMutableMapFieldReflection(\n"
        "    int number) {\n"
        "  switch (number) {\n");
    printer->Indent();
    printer->Indent();
    for (const FieldDescriptor* field : map_fields) {
      const FieldGeneratorInfo* info = context_->GetFieldGeneratorInfo(field);
      printer->Print(
          "case $number$:\n"
          "  return internalGetMutable$capitalized_name$();\n",
          "number", absl::StrCat(field->number()), "capitalized_name",
          info->capitalized_name);
    }
    printer->Print(
        "default:\n"
        "  throw new RuntimeException(\n"
        "      \"Invalid map field number: \" + number);\n");
    printer->Outdent();
    printer->Outdent();
    printer->Print(
        "  }\n"
        "}\n");
  }
  printer->Print(
      "@java.lang.Override\n"
      "protected com.google.protobuf.GeneratedMessage.FieldAccessorTable\n"
      "    internalGetFieldAccessorTable() {\n"
      "  return $fileclass$.internal_$identifier$_fieldAccessorTable\n"
      "      .ensureFieldAccessorsInitialized(\n"
      "          $classname$.class, $classname$.Builder.class);\n"
      "}\n"
      "\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_),
      "fileclass", name_resolver_->GetImmutableClassName(descriptor_->file()),
      "identifier", UniqueFileScopeIdentifier(descriptor_));
}

// ===================================================================

void MessageBuilderGenerator::GenerateCommonBuilderMethods(
    io::Printer* printer) {
  GenerateBuilderConstructors(printer);
  GenerateBuilderClearMethod(printer);
  GenerateBuilderGetDescriptorForTypeMethod(printer);
  GenerateBuilderGetDefaultInstanceForTypeMethod(printer);
  GenerateBuilderBuildMethod(printer);
  GenerateBuildPartial(printer);
  GenerateBuilderExtensionMethods(printer);

  // -----------------------------------------------------------------

  if (context_->HasGeneratedMethods(descriptor_)) {
    GenerateBuilderMergeFromMethods(printer);
  }
}

void MessageBuilderGenerator::GenerateBuilderConstructors(
    io::Printer* printer) {
  // Decide if we really need to have the "maybeForceBuilderInitialization()"
  // method.
  // TODO: Remove the need for this entirely
  bool need_maybe_force_builder_init = false;
  for (int i = 0; i < descriptor_->field_count(); i++) {
    if (descriptor_->field(i)->message_type() != nullptr &&
        !IsRealOneof(descriptor_->field(i)) &&
        HasHasbit(descriptor_->field(i))) {
      need_maybe_force_builder_init = true;
      break;
    }
  }

  const char* force_builder_init = need_maybe_force_builder_init
                                       ? "  maybeForceBuilderInitialization();"
                                       : "";

  printer->Print(
      "// Resolve parameter types so constructor access bridges generated for\n"
      "// targets before Java 11 can inline.\n"
      "static {\n"
      "  java.lang.reflect.Constructor<?>[] unused =\n"
      "      Builder.class.getDeclaredConstructors();\n"
      "}\n"
      "\n"
      "// Construct using $classname$.newBuilder()\n"
      "private Builder() {\n"
      "  this((com.google.protobuf.GeneratedMessage.BuilderParent) null);\n"
      "}\n"
      "\n"
      "private Builder(\n"
      "    com.google.protobuf.GeneratedMessage.BuilderParent parent) {\n"
      "  super(parent);\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_));
  printer->Indent();
  for (int i = 0; i < descriptor_->field_count(); ++i) {
    const auto* field = descriptor_->field(i);
    if (!IsRealOneof(field)) {
      field_generators_.get(field).GenerateBuilderInitializationCode(printer);
    }
  }
  printer->Outdent();
  printer->Print("$force_builder_init$\n}\n",
                 "force_builder_init", force_builder_init);

  if (need_maybe_force_builder_init) {
    printer->Print(
        "private void maybeForceBuilderInitialization() {\n"
        "  if (com.google.protobuf.GeneratedMessage\n"
        "          .alwaysUseFieldBuilders) {\n");

    printer->Indent();
    printer->Indent();
    for (int i = 0; i < descriptor_->field_count(); i++) {
      if (!IsRealOneof(descriptor_->field(i))) {
        field_generators_.get(descriptor_->field(i))
            .GenerateFieldBuilderInitializationCode(printer);
      }
    }
    printer->Outdent();
    printer->Outdent();

    printer->Print(
        "  }\n"
        "}\n");
  }
}

void MessageBuilderGenerator::GenerateBuilderClearMethod(io::Printer* printer) {
  printer->Print(
      "@java.lang.Override\n"
      "public Builder clear() {\n"
      "  super.clear();\n");

  printer->Indent();
  int totalBuilderInts = (descriptor_->field_count() + 31) / 32;
  for (int i = 0; i < totalBuilderInts; i++) {
    printer->Print("$bit_field_name$ = 0;\n", "bit_field_name",
                   GetBitFieldName(i));
  }

  for (int i = 0; i < descriptor_->field_count(); i++) {
    field_generators_.get(descriptor_->field(i))
        .GenerateBuilderClearCode(printer);
  }

  for (const auto& kv : oneof_generators_) {
    kv.second->GenerateBuilderClearMethod(printer);
  }

  printer->Outdent();

  printer->Print(
      "  return this;\n"
      "}\n"
      "\n");
}

void MessageBuilderGenerator::GenerateBuilderGetDescriptorForTypeMethod(
    io::Printer* printer) {
  printer->Print(
      "@java.lang.Override\n"
      "public com.google.protobuf.Descriptors.Descriptor\n"
      "    getDescriptorForType() {\n"
      "  return $fileclass$.internal_$identifier$_descriptor;\n"
      "}\n"
      "\n",
      "fileclass", name_resolver_->GetImmutableClassName(descriptor_->file()),
      "identifier", UniqueFileScopeIdentifier(descriptor_));
}

void MessageBuilderGenerator::GenerateBuilderGetDefaultInstanceForTypeMethod(
    io::Printer* printer) {
  // LITE runtime implements this in GeneratedMessageLite.
  printer->Print(
      "@java.lang.Override\n"
      "public $classname$ getDefaultInstanceForType() {\n"
      "  return $classname$.getDefaultInstance();\n"
      "}\n"
      "\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_));
}

void MessageBuilderGenerator::GenerateBuilderBuildMethod(io::Printer* printer) {
  printer->Print(
      "@java.lang.Override\n"
      "public $classname$ build() {\n"
      "  $classname$ result = buildPartial();\n"
      "  if (!result.isInitialized()) {\n"
      "    throw newUninitializedMessageException(result);\n"
      "  }\n"
      "  return result;\n"
      "}\n"
      "\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_));
}

void MessageBuilderGenerator::GenerateBuilderExtensionMethods(
    io::Printer* printer) {
  // We include these methods only in open source to maintain long term ABI
  // compatibility, and there should be no need to include them in Google3.
  if (google::protobuf::internal::IsOss() && descriptor_->extension_range_count() > 0) {
    printer->Print(
        "public <Type> Builder setExtension(\n"
        "    com.google.protobuf.GeneratedMessage.GeneratedExtension<\n"
        "        $classname$, Type> extension,\n"
        "    Type value) {\n"
        "  return super.setExtension(extension, value);\n"
        "}\n"
        "public <Type> Builder setExtension(\n"
        "    com.google.protobuf.GeneratedMessage.GeneratedExtension<\n"
        "        $classname$, java.util.List<Type>> extension,\n"
        "    int index, Type value) {\n"
        "  return super.setExtension(extension, index, value);\n"
        "}\n"
        "public <Type> Builder addExtension(\n"
        "    com.google.protobuf.GeneratedMessage.GeneratedExtension<\n"
        "        $classname$, java.util.List<Type>> extension,\n"
        "    Type value) {\n"
        "  return super.addExtension(extension, value);\n"
        "}\n"
        "public <Type> Builder clearExtension(\n"
        "    com.google.protobuf.GeneratedMessage.GeneratedExtension<\n"
        "        $classname$, Type> extension) {\n"
        "  return super.clearExtension(extension);\n"
        "}\n",
        "classname", name_resolver_->GetImmutableClassName(descriptor_));
  }
}

void MessageBuilderGenerator::GenerateBuilderMergeFromMethods(
    io::Printer* printer) {
  printer->Print(
      "@java.lang.Override\n"
      "public Builder mergeFrom(com.google.protobuf.Message other) {\n"
      "  if (other instanceof $classname$) {\n"
      "    return mergeFrom(($classname$)other);\n"
      "  } else {\n"
      "    super.mergeFrom(other);\n"
      "    return this;\n"
      "  }\n"
      "}\n"
      "\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_));

  printer->Print(
      "public Builder mergeFrom($classname$ other) {\n"
      // Optimization:  If other is the default instance, we know none of its
      //   fields are set so we can skip the merge.
      "  if (other == $classname$.getDefaultInstance()) return this;\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_));
  printer->Indent();

  // Prepare a list to store generated code for each field and oneof.
  std::vector<std::string> merging_code_list;

  for (int i = 0; i < descriptor_->field_count(); i++) {
    if (!IsRealOneof(descriptor_->field(i))) {
      std::string field_code;
      {
        google::protobuf::io::StringOutputStream field_stream(&field_code);
        google::protobuf::io::Printer field_printer(&field_stream);
        field_generators_.get(descriptor_->field(i))
            .GenerateMergingCode(&field_printer);
      }
      merging_code_list.push_back(field_code);
    }
  }

  // Merge oneof fields.
  for (const auto& kv : oneof_generators_) {
    std::string oneof_code;
    {
      google::protobuf::io::StringOutputStream oneof_stream(&oneof_code);
      google::protobuf::io::Printer oneof_printer(&oneof_stream);
      kv.second->GenerateMergingCode(&oneof_printer, field_generators_);
    }
    merging_code_list.push_back(oneof_code);
  }

  int total_code_blocks = merging_code_list.size();
  std::vector<MergeCodeChunk> subfunction_chunks;

  if (total_code_blocks <= kMergeMethodSplitThreshold) {
    for (const std::string& code_block : merging_code_list) {
      printer->Print(absl::StrReplaceAll(code_block, {{"$", "$$"}}));
    }
    printer->Outdent();
  } else {
    // Partition the snippets into chunks of roughly equal size, with at most
    // kMergeMethodSplitThreshold chunks.
    int chunk_count =
        std::min(kMergeMethodSplitThreshold,
                 (total_code_blocks + kMergeMethodSplitThreshold - 1) /
                     kMergeMethodSplitThreshold);
    int base_chunk_size = total_code_blocks / chunk_count;
    int remainder_elements = total_code_blocks % chunk_count;
    int current_block_index = 0;

    subfunction_chunks.reserve(chunk_count);
    for (int i = 0; i < chunk_count; ++i) {
      int current_chunk_size =
          base_chunk_size + (i < remainder_elements ? 1 : 0);
      std::string method_suffix = absl::StrCat("_", i);
      subfunction_chunks.push_back(
          {current_block_index, current_chunk_size, method_suffix});
      current_block_index += current_chunk_size;
    }

    // Call the generated subfunctions in order.
    for (const auto& chunk : subfunction_chunks) {
      printer->Print("partialMergeFrom$suffix$(other);\n", "suffix",
                     chunk.method_suffix);
    }

    printer->Outdent();
  }

  // if message type has extensions
  if (descriptor_->extension_range_count() > 0) {
    printer->Print("  this.mergeExtensionFields(other);\n");
  }

  printer->Print("  this.mergeUnknownFields(other.getUnknownFields());\n");

  printer->Print("  onChanged();\n");

  printer->Print(
      "  return this;\n"
      "}\n"
      "\n");

  // Generate the actual subfunctions if we split the logic.
  if (total_code_blocks > kMergeMethodSplitThreshold) {
    for (const auto& chunk : subfunction_chunks) {
      GenerateBuilderMergeFromSubfunction(
          printer,
          absl::MakeConstSpan(merging_code_list)
              .subspan(chunk.start_index, chunk.size),
          chunk.method_suffix);
    }
  }
}

void MessageBuilderGenerator::GenerateBuilderMergeFromSubfunction(
    io::Printer* printer, absl::Span<const std::string> merging_code_blocks,
    absl::string_view method_suffix) {
  printer->Print("private void partialMergeFrom$suffix$($classname$ other) {\n",
                 "suffix", method_suffix, "classname",
                 name_resolver_->GetImmutableClassName(descriptor_));
  printer->Indent();

  for (const std::string& code_block : merging_code_blocks) {
    printer->Print(absl::StrReplaceAll(code_block, {{"$", "$$"}}));
  }

  printer->Outdent();
  printer->Print("}\n\n");
}

void MessageBuilderGenerator::GenerateBuildPartial(io::Printer* printer) {
  printer->Print(
      "@java.lang.Override\n"
      "public $classname$ buildPartial() {\n"
      "  $classname$ result = new $classname$(this);\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_));

  printer->Indent();

  // One buildPartial_autosplit_#() per from_bit_field
  int totalInts = (descriptor_->field_count() + 31) / 32;
  if (totalInts > 0) {
    for (int i = 0; i < totalInts; ++i) {
      printer->Print(
          "if ($bit_field_name$ != 0) { "
          "buildPartial_autosplit_$shard$(result); }\n",
          "bit_field_name", GetBitFieldName(i), "shard", absl::StrCat(i));
    }
  }

  printer->Outdent();
  printer->Print(
      "  onBuilt();\n"
      "  return result;\n"
      "}\n"
      "\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_));

  // Build all fields in shards organized by bitfield membership.
  for (int i = 0; i < totalInts; i++) {
    GenerateBuildPartialShard(printer, i);
  }
}

void MessageBuilderGenerator::GenerateBuildPartialShard(io::Printer* printer,
                                                        int shard) {
  printer->Print(
      "private void buildPartial_autosplit_$shard$($classname$ result) {\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_), "shard",
      absl::StrCat(shard));
  printer->Indent();
  GenerateBuildingCode(printer, shard, /*static_parser=*/false);
  printer->Outdent();
  printer->Print("}\n\n");
}

void MessageBuilderGenerator::GenerateBuildingCode(io::Printer* printer,
                                                   int shard,
                                                   bool static_parser) {
  printer->Print(
      "int from_$bit_field_name$ = $bit_field_name$;\n"
      "int to_$bit_field_name$ = 0;\n",
      "bit_field_name", GetBitFieldName(shard));

  int i = shard * 32;
  int shard_end = std::min(i + 32, static_cast<int>(field_generators_.size()));
  for (; i < shard_end; ++i) {
    const ImmutableFieldGenerator& field =
        field_generators_.getInInsertOrder(i);

    // Copy the field from the builder to the message. The static parser holds
    // a oneof's message alternatives as its value, published with the oneof.
    if (static_parser && field.descriptor()->real_containing_oneof() != nullptr &&
        GetJavaType(field.descriptor()) == JAVATYPE_MESSAGE) {
      continue;
    }
    auto vars =
        printer->WithVars(ParsingCallVars(field.descriptor(), static_parser));
    field.GenerateBuildingCode(printer);
  }

  for (const auto& kv : oneof_generators_) {
    kv.second->GenerateBuildingCode(printer, shard, static_parser);
  }

  // Copy the bit field results to the generated message
  printer->Print("result.$bit_field_name$ |= to_$bit_field_name$;\n",
                 "bit_field_name", GetBitFieldName(shard));
}

// ===================================================================

void MessageBuilderGenerator::GenerateBuilderParsingMethods(
    io::Printer* printer) {
  printer->Print(
      "@java.lang.Override\n"
      "public Builder mergeFrom(\n"
      "    com.google.protobuf.CodedInputStream input,\n"
      "    com.google.protobuf.ExtensionRegistryLite extensionRegistry)\n"
      "    throws java.io.IOException {\n"
      "  java.util.Objects.requireNonNull(extensionRegistry);\n"
      "  try {\n");
  printer->Indent();  // method
  printer->Indent();  // try
  GenerateParsingLoop(printer, /*static_parser=*/false);
  printer->Outdent();  // try
  printer->Outdent();  // method
  printer->Print(
      "  } catch (com.google.protobuf.InvalidProtocolBufferException e) {\n"
      "    throw e.unwrapIOException();\n"
      "  } finally {\n"
      "    onChanged();\n"
      "  } // finally\n"
      "  return this;\n"
      "}\n");
}

// Parses as the Builder does, with its state in locals named for its fields, so
// its parsing and building code compiles against them. Its calls to Builder
// methods become the same steps on those locals.
void MessageBuilderGenerator::GenerateStaticParser(io::Printer* printer) {
  auto vars = printer->WithVars(
      {{"classname", name_resolver_->GetImmutableClassName(descriptor_)}});
  // Parsed as an alternative, it returns its Builder if it hands over, as the
  // parent's Builder would hold it.
  bool hosted = HasHostedStaticParser(descriptor_, context_);
  printer->Print(
      "\n"
      "private static $classname$$or_builder$ parsePartialFrom(\n"
      "    com.google.protobuf.CodedInputStream input,\n"
      "    com.google.protobuf.ExtensionRegistryLite extensionRegistry$hosted$)\n"
      "    throws com.google.protobuf.InvalidProtocolBufferException {\n",
      "or_builder", hosted ? "OrBuilder" : "", "hosted",
      hosted ? ",\n    boolean hosted" : "");
  printer->Indent();
  if (HasMessageFields(descriptor_)) {
    // Forced field builders change how the Builder parses message fields.
    printer->Print(
        "if (alwaysUseFieldBuilders()) {\n"
        "  Builder builder = new Builder();\n"
        "  try {\n"
        "    builder.mergeFrom(input, extensionRegistry);\n"
        "  } catch (java.lang.Exception e) {\n"
        "    throwParseException(e, builder.buildPartial());\n"
        "  }\n"
        "  return builder.buildPartial();\n"
        "}\n");
  }
  int total_ints = (descriptor_->field_count() + 31) / 32;
  for (int i = 0; i < total_ints; ++i) {
    printer->Print("int $bit_field_name$ = 0;\n", "bit_field_name",
                   GetBitFieldName(i));
  }
  for (int i = 0; i < descriptor_->real_oneof_decl_count(); ++i) {
    printer->Print(
        "int $name$Case_ = 0;\n"
        "java.lang.Object $name$_ = null;\n",
        "name",
        context_->GetOneofGeneratorInfo(descriptor_->real_oneof_decl(i))->name);
  }
  for (int i = 0; i < descriptor_->field_count(); ++i) {
    const FieldDescriptor* field = descriptor_->field(i);
    if (field->real_containing_oneof() == nullptr) {
      field_generators_.get(field).GenerateStaticParsingLocals(printer);
    }
  }
  printer->Print("com.google.protobuf.UnknownFieldSet.Builder unknownFields = null;\n");
  if (HasPendingField(descriptor_)) {
    printer->Print("int pendingTag = 0;\n");
  }
  printer->Print(
      "java.lang.Exception failure = null;\n"
      "java.util.Objects.requireNonNull(extensionRegistry);\n"
      "try {\n");
  printer->Indent();
  GenerateParsingLoop(printer, /*static_parser=*/true);
  printer->Outdent();
  // As the Builder's parsing, then the parser's handling of its failure.
  printer->Print(
      "} catch (com.google.protobuf.InvalidProtocolBufferException e) {\n"
      "  failure = e.unwrapIOException();\n"
      "} catch (java.lang.Exception e) {\n"
      "  failure = e;\n"
      "}\n");
  GenerateHandOver(printer);
  printer->Print("$classname$ result = new $classname$(null);\n");
  for (int i = 0; i < total_ints; ++i) {
    printer->Print("if ($bit_field_name$ != 0) {\n", "bit_field_name",
                   GetBitFieldName(i));
    printer->Indent();
    GenerateBuildingCode(printer, i, /*static_parser=*/true);
    printer->Outdent();
    printer->Print("}\n");
  }
  printer->Print(
      "if (unknownFields != null) {\n"
      "  setUnknownFields(result, unknownFields.build());\n"
      "}\n"
      "if (failure != null) {\n"
      "  throwParseException(failure, result);\n"
      "}\n"
      "return result;\n");
  printer->Outdent();
  printer->Print("}\n");
}

// Input a serializer wouldn't write is parsed by the Builder from where the
// static parser stopped. Its state is the static parser's locals, which have the
// names of its fields.
void MessageBuilderGenerator::GenerateHandOver(io::Printer* printer) {
  if (!HasPendingField(descriptor_)) return;
  printer->Print(
      "if (pendingTag != 0) {\n"
      "  Builder builder = new Builder();\n");
  printer->Indent();
  GenerateStateCopy(printer, "builder.", "", /*field_builders=*/false);
  printer->Print(
      "if (unknownFields != null) {\n"
      "  builder.setUnknownFieldSetBuilder(unknownFields);\n"
      "}\n");
  if (RetainsParsedAlternatives(descriptor_)) {
    printer->Print("builder.retainParsedAlternatives();\n");
  }
  printer->Outdent();
  printer->Print(
      "  try {\n"
      "    builder.mergeFrom(input, extensionRegistry, pendingTag);\n"
      "  } catch (java.lang.Exception e) {\n"
      "    throwParseException(e, builder.buildPartial());\n"
      "  }\n"
      "  return $result$;\n"
      "}\n",
      "result", HasHostedStaticParser(descriptor_, context_)
                    ? "hosted ? builder : builder.buildPartial()"
                    : "builder.buildPartial()");
}

// The Builder's state, between the static parser's locals and a Builder, or
// between Builders, which have the same names.
void MessageBuilderGenerator::GenerateStateCopy(io::Printer* printer,
                                                absl::string_view to,
                                                absl::string_view from,
                                                bool field_builders) {
  auto vars = printer->WithVars({{"to", to}, {"from", from}});
  for (int i = 0; i < (descriptor_->field_count() + 31) / 32; ++i) {
    printer->Print("$to$$name$ = $from$$name$;\n", "name", GetBitFieldName(i));
  }
  for (int i = 0; i < descriptor_->real_oneof_decl_count(); ++i) {
    printer->Print(
        "$to$$name$Case_ = $from$$name$Case_;\n"
        "$to$$name$_ = $from$$name$_;\n",
        "name",
        context_->GetOneofGeneratorInfo(descriptor_->real_oneof_decl(i))->name);
  }
  for (int i = 0; i < descriptor_->field_count(); ++i) {
    const FieldDescriptor* field = descriptor_->field(i);
    auto field_vars = printer->WithVars(
        {{"name", context_->GetFieldGeneratorInfo(field)->name}});
    if (field->real_containing_oneof() == nullptr) {
      printer->Print("$to$$name$_ = $from$$name$_;\n");
    }
    if (field_builders && GetJavaType(field) == JAVATYPE_MESSAGE &&
        !field->is_map()) {
      printer->Print("$to$$name$Builder_ = $from$$name$Builder_;\n");
    }
  }
}

void MessageBuilderGenerator::GenerateHandOverMethods(io::Printer* printer) {
  if (HasHostedStaticParser(descriptor_, context_)) {
    GenerateAdoptMethod(printer);
  }
  if (!HasPendingField(descriptor_)) return;
  std::vector<const FieldDescriptor*> fields;
  for (const FieldDescriptor* field : SortFieldsByNumber(descriptor_)) {
    if (HandsOver(field)) fields.push_back(field);
  }
  printer->Print(
      "\n"
      "private Builder mergeFrom(\n"
      "    com.google.protobuf.CodedInputStream input,\n"
      "    com.google.protobuf.ExtensionRegistryLite extensionRegistry,\n"
      "    int tag)\n"
      "    throws java.io.IOException {\n"
      "  try {\n"
      "    switch (tag) {\n");
  printer->Indent();
  printer->Indent();
  printer->Indent();
  for (const FieldDescriptor* field : fields) {
    GenerateBuilderFieldParsingCase(printer, field, /*static_parser=*/false);
  }
  printer->Outdent();
  printer->Outdent();
  printer->Outdent();
  printer->Print(
      "    }\n"
      "  } catch (com.google.protobuf.InvalidProtocolBufferException e) {\n"
      "    throw e.unwrapIOException();\n"
      "  }\n"
      "  return mergeFrom(input, extensionRegistry);\n"
      "}\n");
  if (!RetainsParsedAlternatives(descriptor_)) return;
  // The Builder reads message alternatives through their field builders, and
  // their Builders through their own.
  printer->Print(
      "\n"
      "private void retainParsedAlternatives() {\n");
  for (int i = 0; i < descriptor_->real_oneof_decl_count(); ++i) {
    const OneofDescriptor* oneof = descriptor_->real_oneof_decl(i);
    auto vars = printer->WithVars(
        {{"value", context_->GetOneofGeneratorInfo(oneof)->name}});
    printer->Print("  switch ($value$Case_) {\n");
    for (const FieldDescriptor* field : fields) {
      if (field->real_containing_oneof() != oneof) continue;
      auto field_vars = printer->WithVars(
          {{"number", absl::StrCat(field->number())},
           {"capitalized_name",
            context_->GetFieldGeneratorInfo(field)->capitalized_name},
           {"type", field->message_type() == nullptr
                        ? ""
                        : name_resolver_->GetImmutableClassName(
                              field->message_type())}});
      if (IsParsedAlternative(field)) {
        printer->Print(
            "    case $number$:\n"
            "      internalGet$capitalized_name$FieldBuilder();\n"
            "      break;\n");
      } else if (IsHostedAlternative(field)) {
        printer->Print(
            "    case $number$:\n"
            "      if ($value$_ instanceof com.google.protobuf.Message.Builder) {\n"
            "        com.google.protobuf.Message.Builder parsed =\n"
            "            (com.google.protobuf.Message.Builder) $value$_;\n"
            "        $value$_ = $type$.getDefaultInstance();\n"
            "        adopt($type$.parser(),\n"
            "            internalGet$capitalized_name$FieldBuilder().getBuilder(), parsed);\n"
            "      } else {\n"
            "        retainParsedAlternatives($type$.parser(),\n"
            "            internalGet$capitalized_name$FieldBuilder().getBuilder());\n"
            "      }\n"
            "      break;\n");
      }
    }
    printer->Print("  }\n");
  }
  printer->Print("}\n");
}

// Takes the state of a Builder its static parser returned to a parent, whose
// field builder holds this one.
void MessageBuilderGenerator::GenerateAdoptMethod(io::Printer* printer) {
  printer->Print(
      "\n"
      "private void adopt(Builder parsed) {\n");
  printer->Indent();
  GenerateStateCopy(printer, "", "parsed.", /*field_builders=*/true);
  printer->Outdent();
  printer->Print(
      "  setUnknownFields(parsed.getUnknownFields());\n"
      "  onChanged();\n"
      "}\n");
}

void MessageBuilderGenerator::GenerateParsingLoop(io::Printer* printer,
                                                  bool static_parser) {
  auto vars = printer->WithVars(
      {{"parse_unknown_field",
        static_parser
            ? "(shouldDiscardUnknownFields(input) ? input.skipField(tag) : "
              "(unknownFields == null ? (unknownFields = "
              "com.google.protobuf.UnknownFieldSet.newBuilder()) : "
              "unknownFields).mergeFieldFrom(tag, input))"
            : "super.parseUnknownField(input, extensionRegistry, tag)"}});
  printer->Print(
      "boolean done = false;\n"
      "while (!done) {\n"
      "  int tag = input.readTag();\n"
      "  switch (tag) {\n"
      "    case 0:\n"  // zero signals EOF / limit reached
      "      done = true;\n"
      "      break;\n");
  printer->Indent();  // while
  printer->Indent();  // switch
  GenerateBuilderFieldParsingCases(printer, static_parser);
  printer->Outdent();  // switch
  printer->Outdent();  // while
  printer->Print(
      "    default: {\n"
      "      if (!$parse_unknown_field$) {\n"
      "        done = true; // was an endgroup tag\n"
      "      }\n"
      "      break;\n"
      "    } // default:\n"
      "  } // switch (tag)\n"
      "} // while (!done)\n");
}

void MessageBuilderGenerator::GenerateBuilderFieldParsingCases(
    io::Printer* printer, bool static_parser) {
  std::vector<const FieldDescriptor*> sorted_fields(
      SortFieldsByNumber(descriptor_));
  std::vector<SharedCase> printed;
  for (int i = 0; i < descriptor_->field_count(); i++) {
    const FieldDescriptor* field = sorted_fields[i];
    if (static_parser && IsSharedAlternative(field)) {
      // Printed once, at the first of the alternatives it parses.
      SharedCase shared = {field->real_containing_oneof(),
                           IsHostedAlternative(field),
                           GetType(field) == FieldDescriptor::TYPE_GROUP};
      if (std::find(printed.begin(), printed.end(), shared) == printed.end()) {
        printed.push_back(shared);
        GenerateAlternativesCase(printer, field);
      }
      continue;
    }
    GenerateBuilderFieldParsingCase(printer, field, static_parser);
    if (field->is_packable()) {
      GenerateBuilderPackedFieldParsingCase(printer, field, static_parser);
    }
  }
}

// A oneof's message alternatives, which hold the same state and differ only in
// type and bit, share a case in the static parser.
void MessageBuilderGenerator::GenerateAlternativesCase(
    io::Printer* printer, const FieldDescriptor* alternative) {
  const OneofDescriptor* oneof = alternative->real_containing_oneof();
  bool hosted = IsHostedAlternative(alternative);
  bool group = GetType(alternative) == FieldDescriptor::TYPE_GROUP;
  std::vector<const FieldDescriptor*> fields;
  absl::btree_map<int, bool> bit_fields;
  for (const FieldDescriptor* field : SortFieldsByNumber(descriptor_)) {
    if (IsSharedAlternative(field) && field->real_containing_oneof() == oneof &&
        IsHostedAlternative(field) == hosted &&
        (GetType(field) == FieldDescriptor::TYPE_GROUP) == group) {
      fields.push_back(field);
      bit_fields[field_generators_.get(field).GetBitIndex() / 32] = true;
    }
  }
  auto vars = printer->WithVars(
      {{"value", context_->GetOneofGeneratorInfo(oneof)->name}});
  for (const FieldDescriptor* field : fields) {
    printer->Print("case $tag$:\n", "tag",
                   absl::StrCat(static_cast<int32_t>(WireFormat::MakeTag(field))));
  }
  printer->Print(
      "{\n"
      "  if ($value$Case_ != 0) {\n"
      "    pendingTag = tag;\n"
      "    done = true;\n"
      "    break;\n"
      "  }\n"
      "  com.google.protobuf.Parser<? extends com.google.protobuf.MessageLite> parser;\n"
      "  java.lang.Object value;\n"
      "  int mask;\n");
  if (bit_fields.size() > 1) printer->Print("  int bits;\n");
  printer->Print("  switch (tag) {\n");
  for (size_t i = 0; i < fields.size(); ++i) {
    int bit = field_generators_.get(fields[i]).GetBitIndex();
    printer->Print(
        i + 1 < fields.size() ? "    case $tag$:\n" : "    default:\n", "tag",
        absl::StrCat(static_cast<int32_t>(WireFormat::MakeTag(fields[i]))));
    printer->Print(
        "      parser = $type$.parser();\n"
        "      value = $type$.getDefaultInstance();\n"
        "      mask = 0x$mask$;\n",
        "type", name_resolver_->GetImmutableClassName(fields[i]->message_type()),
        "mask", absl::StrCat(absl::Hex(1u << (bit % 32), absl::kZeroPad8)));
    if (bit_fields.size() > 1) {
      printer->Print("      bits = $bits$;\n", "bits", absl::StrCat(bit / 32));
    }
    if (i + 1 < fields.size()) printer->Print("      break;\n");
  }
  printer->Print("  }\n");
  if (hosted) {
    // Generated code from before this can't be hosted.
    printer->Print(
        "  if (!parsesAlternatives(parser)) {\n"
        "    pendingTag = tag;\n"
        "    done = true;\n"
        "    break;\n"
        "  }\n");
  }
  // As the Builder, the case is set before the payload.
  printer->Print(
      "  $value$Case_ = tag >>> 3;\n"
      "  $value$_ = value;\n");
  if (bit_fields.size() > 1) {
    printer->Print("  switch (bits) {\n");
    for (const auto& kv : bit_fields) {
      printer->Print(
          "    case $index$:\n"
          "      $bit_field$ |= mask;\n"
          "      break;\n",
          "index", absl::StrCat(kv.first), "bit_field", GetBitFieldName(kv.first));
    }
    printer->Print("  }\n");
  } else {
    printer->Print("  $bit_field$ |= mask;\n", "bit_field",
                   GetBitFieldName(bit_fields.begin()->first));
  }
  printer->Print(
      group    ? "  try {\n"
                 "    $value$_ = input.readGroup(tag >>> 3, parser, extensionRegistry);\n"
      : hosted ? "  final int oldLimit = input.pushLimitBeforeMessage();\n"
                 "  try {\n"
                 "    $value$_ = parseAlternative(parser, input, extensionRegistry);\n"
               : "  final int oldLimit = input.pushLimitBeforeMessage();\n"
                 "  try {\n"
                 "    $value$_ = parser.parsePartialFrom(input, extensionRegistry);\n");
  printer->Print(
      "  } catch (com.google.protobuf.InvalidProtocolBufferException e) {\n"
      "    if (e.getUnfinishedMessage() != null) {\n"
      "      $value$_ = e.getUnfinishedMessage();\n"
      "    }\n"
      "    throw e;\n"
      "  }\n");
  if (!group) printer->Print("  input.popLimitAfterMessage(oldLimit);\n");
  if (hosted) {
    // The alternative handed over, so this does after it.
    printer->Print(
        "  if ($value$_ instanceof com.google.protobuf.Message.Builder) {\n"
        "    pendingTag = -1;\n"
        "    done = true;\n"
        "  }\n");
  }
  printer->Print(
      "  break;\n"
      "}\n");
}

void MessageBuilderGenerator::GenerateBuilderFieldParsingCase(
    io::Printer* printer, const FieldDescriptor* field, bool static_parser) {
  uint32_t tag = WireFormatLite::MakeTag(
      field->number(), WireFormat::WireTypeForFieldType(field->type()));
  std::string tagString = absl::StrCat(static_cast<int32_t>(tag));
  printer->Print("case $tag$: {\n", "tag", tagString);
  printer->Indent();

  auto vars = printer->WithVars(ParsingCallVars(field, static_parser));
  if (!static_parser) {
    field_generators_.get(field).GenerateBuilderParsingCode(printer);
  } else if (field->real_containing_oneof() != nullptr &&
             GetJavaType(field) == JAVATYPE_MESSAGE) {
    // Its Builder can hold state its message doesn't, so the Builder parses it.
    printer->Print(
        "pendingTag = tag;\n"
        "done = true;\n");
  } else {
    if (HandsOver(field)) {
      const OneofDescriptor* oneof = field->real_containing_oneof();
      std::string occurred =
          oneof != nullptr
              ? absl::StrCat(context_->GetOneofGeneratorInfo(oneof)->name,
                             "Case_ != 0")
              : absl::StrCat(context_->GetFieldGeneratorInfo(field)->name,
                             "_ != null");
      printer->Print(
          "if ($occurred$) {\n"
          "  pendingTag = tag;\n"
          "  done = true;\n"
          "  break;\n"
          "}\n",
          "occurred", occurred);
    }
    field_generators_.get(field).GenerateInlineParsingCode(printer);
  }

  printer->Outdent();
  printer->Print(
      "  break;\n"
      "} // case $tag$\n",
      "tag", tagString);
}

void MessageBuilderGenerator::GenerateBuilderPackedFieldParsingCase(
    io::Printer* printer, const FieldDescriptor* field, bool static_parser) {
  // To make packed = true wire compatible, we generate parsing code from a
  // packed version of this field regardless of field->options().packed().
  uint32_t tag = WireFormatLite::MakeTag(
      field->number(), WireFormatLite::WIRETYPE_LENGTH_DELIMITED);
  std::string tagString = absl::StrCat(static_cast<int32_t>(tag));
  printer->Print("case $tag$: {\n", "tag", tagString);
  printer->Indent();

  auto vars = printer->WithVars(ParsingCallVars(field, static_parser));
  field_generators_.get(field).GenerateBuilderParsingCodeFromPacked(printer);

  printer->Outdent();
  printer->Print(
      "  break;\n"
      "} // case $tag$\n",
      "tag", tagString);
}

// The Builder methods its parsing and building code calls. A static parser
// instead performs their steps on its locals.
absl::flat_hash_map<std::string, std::string>
MessageBuilderGenerator::ParsingCallVars(const FieldDescriptor* field,
                                         bool static_parser) const {
  const std::string& cap = context_->GetFieldGeneratorInfo(field)->capitalized_name;
  const OneofDescriptor* oneof = field->real_containing_oneof();
  if (!static_parser) {
    return {
        {"ensure_mutable", absl::StrCat("ensure", cap, "IsMutable(")},
        {"mutable_map", absl::StrCat("internalGetMutable", cap, "()")},
        {"map_field", absl::StrCat("internalGet", cap, "()")},
        {"builder_on_changed", "onChanged();"},
        {"merge_unknown_varint", "mergeUnknownVarintField("},
        {"merge_unknown_length_delimited", "mergeUnknownLengthDelimitedField("},
        {"clear_oneof_has_bits",
         oneof == nullptr
             ? ""
             : absl::StrCat("clear",
                            context_->GetOneofGeneratorInfo(oneof)->capitalized_name,
                            "HasBits()")}};
  }
  std::string unknown_fields =
      "(unknownFields == null ? (unknownFields = "
      "com.google.protobuf.UnknownFieldSet.newBuilder()) : unknownFields)";
  absl::flat_hash_map<std::string, std::string> vars =
      field_generators_.get(field).StaticParsingCallVars();
  vars.insert(
      {{"builder_on_changed", ""},
       {"merge_unknown_varint", absl::StrCat(unknown_fields, ".mergeVarintField(")},
       {"merge_unknown_length_delimited",
        absl::StrCat(unknown_fields, ".mergeLengthDelimitedField(")},
       {"clear_oneof_has_bits",
        oneof == nullptr ? ""
                         : oneof_generators_.at(oneof->index())->ClearHasBits()}});
  return vars;
}

// ===================================================================

void MessageBuilderGenerator::GenerateIsInitialized(io::Printer* printer) {
  // If the message transitively has no required fields or extensions,
  // isInitialized() is always true.
  if (!HasRequiredFields(descriptor_)) {
    printer->Print(
        "@java.lang.Override\n"
        "public final boolean isInitialized() {\n"
        "  return true;\n"
        "}\n"
        "\n");
    return;
  }

  printer->Print(
      "@java.lang.Override\n"
      "public final boolean isInitialized() {\n");
  printer->Indent();

  // Check that all required fields in this message are set.
  // TODO:  We can optimize this when we switch to putting all the
  //   "has" fields into a single bitfield.
  for (int i = 0; i < descriptor_->field_count(); i++) {
    const FieldDescriptor* field = descriptor_->field(i);
    const FieldGeneratorInfo* info = context_->GetFieldGeneratorInfo(field);

    if (field->is_required()) {
      printer->Print(
          "if (!has$name$()) {\n"
          "  return false;\n"
          "}\n",
          "name", info->capitalized_name);
    }
  }

  // Now check that all embedded messages are initialized.
  for (int i = 0; i < descriptor_->field_count(); i++) {
    const FieldDescriptor* field = descriptor_->field(i);
    const FieldGeneratorInfo* info = context_->GetFieldGeneratorInfo(field);
    if (GetJavaType(field) == JAVATYPE_MESSAGE &&
        HasRequiredFields(field->message_type())) {
      if (field->is_required()) {
        printer->Print(
            "if (!get$name$().isInitialized()) {\n"
            "  return false;\n"
            "}\n",
            "type",
            name_resolver_->GetImmutableClassName(field->message_type()),
            "name", info->capitalized_name);
      } else if (field->is_repeated()) {
        if (IsMapEntry(field->message_type())) {
          printer->Print(
              "for ($type$ item : get$name$Map().values()) {\n"
              "  if (!item.isInitialized()) {\n"
              "    return false;\n"
              "  }\n"
              "}\n",
              "type",
              MapValueImmutableClassdName(field->message_type(),
                                          name_resolver_),
              "name", info->capitalized_name);
        } else {
          printer->Print(
              "for (int i = 0; i < get$name$Count(); i++) {\n"
              "  if (!get$name$(i).isInitialized()) {\n"
              "    return false;\n"
              "  }\n"
              "}\n",
              "type",
              name_resolver_->GetImmutableClassName(field->message_type()),
              "name", info->capitalized_name);
        }
      } else {
        printer->Print(
            "if (has$name$()) {\n"
            "  if (!get$name$().isInitialized()) {\n"
            "    return false;\n"
            "  }\n"
            "}\n",
            "name", info->capitalized_name);
      };
    }
  }

  if (descriptor_->extension_range_count() > 0) {
    printer->Print(
        "if (!extensionsAreInitialized()) {\n"
        "  return false;\n"
        "}\n");
  }

  printer->Outdent();

  printer->Print(
      "  return true;\n"
      "}\n"
      "\n");
}

// ===================================================================

}  // namespace java
}  // namespace compiler
}  // namespace protobuf
}  // namespace google

#include "google/protobuf/port_undef.inc"
