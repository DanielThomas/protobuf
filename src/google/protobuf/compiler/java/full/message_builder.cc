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
#include "absl/container/btree_set.h"
#include "absl/log/absl_check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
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

// Whether a oneof alternative whose Builder can hold state its message doesn't
// is parsed by its static parser, if its generated code has one, which returns
// its Builder if it had to use one.
bool IsHostedAlternative(const FieldDescriptor* field) {
  return field->real_containing_oneof() != nullptr &&
         GetJavaType(field) == JAVATYPE_MESSAGE &&
         GetType(field) != FieldDescriptor::TYPE_GROUP &&
         !IsParsedAlternative(field);
}

// Whether the static parser holds the field's Builder bit in a local: a
// singular field with presence the message's parse methods don't set, or a map,
// whose bit records that it was created.
bool HasStaticParserBit(const FieldDescriptor* field) {
  return field->is_map() ||
         (!field->is_repeated() && field->real_containing_oneof() == nullptr &&
          GetJavaType(field) != JAVATYPE_MESSAGE && HasHasbit(field));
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

// Whether a oneof has alternatives whose static parsers can return their
// Builder.
bool HostsAlternatives(const OneofDescriptor* oneof) {
  for (int i = 0; i < oneof->field_count(); ++i) {
    if (IsHostedAlternative(oneof->field(i))) return true;
  }
  return false;
}

bool HasMessageFields(const Descriptor* descriptor) {
  for (int i = 0; i < descriptor->field_count(); ++i) {
    if (GetJavaType(descriptor->field(i)) == JAVATYPE_MESSAGE) return true;
  }
  return false;
}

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
  return true;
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
      "private Builder() {\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_));
  // Each constructor initializes the fields itself, as delegating would add a
  // level of inlining to every Builder's construction.
  auto initialize = [&] {
    printer->Indent();
    for (int i = 0; i < descriptor_->field_count(); ++i) {
      const auto* field = descriptor_->field(i);
      if (!IsRealOneof(field)) {
        field_generators_.get(field).GenerateBuilderInitializationCode(printer);
      }
    }
    printer->Outdent();
    printer->Print("$force_builder_init$\n}\n", "force_builder_init",
                   force_builder_init);
  };
  initialize();
  printer->Print(
      "\n"
      "private Builder(\n"
      "    com.google.protobuf.GeneratedMessage.BuilderParent parent) {\n"
      "  super(parent);\n");
  initialize();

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
      "private void buildPartial_autosplit_$shard$($classname$ result) {\n"
      "  int from_$bit_field_name$ = $bit_field_name$;\n"
      "  int to_$bit_field_name$ = 0;\n",
      "classname", name_resolver_->GetImmutableClassName(descriptor_), "shard",
      absl::StrCat(shard), "bit_field_name", GetBitFieldName(shard));
  printer->Indent();

  int i = shard * 32;
  int shard_end = std::min(i + 32, static_cast<int>(field_generators_.size()));
  for (; i < shard_end; ++i) {
    const ImmutableFieldGenerator& field =
        field_generators_.getInInsertOrder(i);

    // Copy the field from the builder to the message
    auto vars = printer->WithVars(
        ParsingCallVars(field.descriptor(), /*static_parser=*/false));
    field.GenerateBuildingCode(printer);
  }

  for (const auto& kv : oneof_generators_) {
    if (kv.second->HasScalarFields(shard)) {
      kv.second->GenerateBuildingCode(printer, shard);
    }
  }

  printer->Outdent();

  // Copy the bit field results to the generated message
  printer->Print(
      "  result.$bit_field_name$ |= to_$bit_field_name$;\n"
      "}\n\n",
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
      "static $classname$$or_builder$ parsePartialFrom(\n"
      "    com.google.protobuf.CodedInputStream input,\n"
      "    com.google.protobuf.ExtensionRegistryLite extensionRegistry",
      "or_builder", hosted ? "OrBuilder" : "");
  if (hosted) printer->Print(",\n    boolean hosted");
  printer->Print(
      ")\n"
      "    throws com.google.protobuf.InvalidProtocolBufferException {\n");
  printer->Indent();
  printer->Print("$classname$ result = new $classname$(null);\n");
  if (HasPendingField(descriptor_)) {
    printer->Print("int pendingTag = 0;\n");
  }
  for (int word : StaticParserBitWords()) {
    printer->Print("int $bit_field_name$ = 0;\n", "bit_field_name",
                   GetBitFieldName(word));
  }
  for (int i = 0; i < descriptor_->real_oneof_decl_count(); ++i) {
    if (HostsAlternatives(descriptor_->real_oneof_decl(i))) {
      printer->Print("java.lang.Object $name$Builder = null;\n", "name",
                     context_->GetOneofGeneratorInfo(descriptor_->real_oneof_decl(i))->name);
    }
  }
  printer->Print("com.google.protobuf.UnknownFieldSet.Builder unknownFields = null;\n");
  printer->Print(
      "java.lang.Exception failure = null;\n"
      "try {\n");
  printer->Indent();
  GenerateParsingLoop(printer, /*static_parser=*/true);
  printer->Outdent();
  printer->Print(
      "} catch (java.lang.Exception e) {\n"
      "  failure = e;\n"
      "}\n"
      "return finishParsing($handover$failure, result, $state$);\n",
      "handover", HasPendingField(descriptor_) ? HandOverArguments() : "",
      "state", StaticParserStateArguments());
  printer->Outdent();
  printer->Print("}\n");

  // Out of the parsing loop's method: the handover, or what building does,
  // then the parser's handling of a failure.
  std::vector<std::string> parameters;
  if (HasPendingField(descriptor_)) parameters = HandOverParameters();
  parameters.push_back("java.lang.Exception failure");
  GenerateStaticParserMethodHeader(printer, "finishParsing", parameters);
  printer->Indent();
  if (HasPendingField(descriptor_)) {
    printer->Print(
        "if (pendingTag != 0) {\n"
        "  return handOver(input, extensionRegistry, pendingTag$hosted$, result, "
        "$state$);\n"
        "}\n",
        "hosted", hosted ? ", hosted" : "", "state",
        StaticParserStateArguments());
  }
  GenerateFinishing(printer, /*oneofs=*/true);
  printer->Print(
      "if (failure != null) {\n"
      "  throwParseException(failure, result);\n"
      "}\n"
      "return result;\n");
  printer->Outdent();
  printer->Print("}\n");
  GenerateHandOver(printer);
  auto result_vars = printer->WithVars(
      {{"result_type", name_resolver_->GetImmutableClassName(descriptor_)}});
  for (int i = 0; i < descriptor_->field_count(); ++i) {
    const FieldDescriptor* field = descriptor_->field(i);
    if (field->real_containing_oneof() != nullptr &&
        GetJavaType(field) == JAVATYPE_MESSAGE && !IsParsedAlternative(field)) {
      continue;
    }
    field_generators_.get(field).GenerateStaticParseMethod(printer);
  }
  for (int i = 0; i < descriptor_->real_oneof_decl_count(); ++i) {
    if (HostsAlternatives(descriptor_->real_oneof_decl(i))) {
      GenerateHostedAlternativesMethods(printer, descriptor_->real_oneof_decl(i));
    }
  }
}

// The words of the Builder's bits the static parser holds.
std::vector<int> MessageBuilderGenerator::StaticParserBitWords() const {
  absl::btree_set<int> words;
  for (int i = 0; i < descriptor_->field_count(); ++i) {
    const FieldDescriptor* field = descriptor_->field(i);
    if (HasStaticParserBit(field)) {
      words.insert(field_generators_.get(field).GetBitIndex() / 32);
    }
  }
  return std::vector<int>(words.begin(), words.end());
}

// The state the static parser holds in locals rather than the message: the
// Builder's bits, Builders hosted alternatives return, and unknown fields.
std::vector<std::pair<std::string, std::string>>
MessageBuilderGenerator::StaticParserState() const {
  std::vector<std::pair<std::string, std::string>> state;
  for (int word : StaticParserBitWords()) {
    state.push_back({"int", GetBitFieldName(word)});
  }
  for (int i = 0; i < descriptor_->real_oneof_decl_count(); ++i) {
    if (HostsAlternatives(descriptor_->real_oneof_decl(i))) {
      state.push_back({"java.lang.Object",
                       absl::StrCat(context_->GetOneofGeneratorInfo(
                                        descriptor_->real_oneof_decl(i))->name,
                                    "Builder")});
    }
  }
  state.push_back({"com.google.protobuf.UnknownFieldSet.Builder", "unknownFields"});
  return state;
}

std::string MessageBuilderGenerator::HandOverArguments() const {
  return absl::StrCat("input, extensionRegistry, pendingTag, ",
                      HasHostedStaticParser(descriptor_, context_) ? "hosted, "
                                                                   : "");
}

std::vector<std::string> MessageBuilderGenerator::HandOverParameters() const {
  std::vector<std::string> parameters = {
      "com.google.protobuf.CodedInputStream input",
      "com.google.protobuf.ExtensionRegistryLite extensionRegistry",
      "int pendingTag"};
  if (HasHostedStaticParser(descriptor_, context_)) {
    parameters.push_back("boolean hosted");
  }
  return parameters;
}

std::string MessageBuilderGenerator::StaticParserStateArguments() const {
  std::vector<std::string> names;
  for (const auto& kv : StaticParserState()) names.push_back(kv.second);
  return absl::StrJoin(names, ", ");
}

// A method of the static parser's that takes the given parameters, then the
// message and the state held in locals.
void MessageBuilderGenerator::GenerateStaticParserMethodHeader(
    io::Printer* printer, absl::string_view name,
    std::vector<std::string> parameters) {
  parameters.push_back(absl::StrCat(
      name_resolver_->GetImmutableClassName(descriptor_), " result"));
  for (const auto& kv : StaticParserState()) {
    parameters.push_back(absl::StrCat(kv.first, " ", kv.second));
  }
  printer->Print("\nprivate static $classname$$or_builder$ $name$(\n", "or_builder",
                 HasHostedStaticParser(descriptor_, context_) ? "OrBuilder" : "",
                 "name", name);
  printer->Indent();
  printer->Indent();
  for (size_t i = 0; i < parameters.size(); ++i) {
    printer->Print("$parameter$$end$\n", "parameter", parameters[i], "end",
                   i + 1 < parameters.size() ? "," : ")");
  }
  printer->Print("throws com.google.protobuf.InvalidProtocolBufferException {\n");
  printer->Outdent();
  printer->Outdent();
}

// Input a serializer wouldn't write is parsed by the Builder from where the
// static parser stopped. The Builder merges the message parsed so far, then
// takes the state the message doesn't hold.
void MessageBuilderGenerator::GenerateHandOver(io::Printer* printer) {
  if (!HasPendingField(descriptor_)) return;
  bool hosted = HasHostedStaticParser(descriptor_, context_);
  GenerateStaticParserMethodHeader(printer, "handOver", HandOverParameters());
  printer->Indent();
  GenerateFinishing(printer, /*oneofs=*/false);
  printer->Print(
      "Builder builder = new Builder();\n"
      "builder.mergeFrom(result);\n");
  for (int i = 0; i < descriptor_->real_oneof_decl_count(); ++i) {
    if (HostsAlternatives(descriptor_->real_oneof_decl(i))) {
      printer->Print(
          "if ($name$Builder != null) {\n"
          "  builder.$name$_ = $name$Builder;\n"
          "}\n",
          "name",
          context_->GetOneofGeneratorInfo(descriptor_->real_oneof_decl(i))->name);
    }
  }
  if (RetainsParsedAlternatives(descriptor_)) {
    printer->Print("builder.retainParsedAlternatives();\n");
  }
  printer->Print(
      "try {\n"
      "  builder.mergeFrom(input, extensionRegistry, pendingTag);\n"
      "} catch (java.lang.Exception e) {\n"
      "  throwParseException(e, builder.buildPartial(result));\n"
      "}\n"
      "return $result$;\n",
      "result", hosted ? "hosted ? builder : builder.buildPartial(result)"
                       : "builder.buildPartial(result)");
  printer->Outdent();
  printer->Print("}\n");

  // Builds into the message the static parser created, which holds no more
  // than the Builder merged from it.
  printer->Print(
      "\n"
      "private $classname$ buildPartial($classname$ result) {\n"
      "  setUnknownFields(result, getUnknownFields());\n");
  for (int i = 0; i < (descriptor_->field_count() + 31) / 32; ++i) {
    printer->Print(
        "  if ($bit_field_name$ != 0) { buildPartial_autosplit_$shard$(result); }\n",
        "bit_field_name", GetBitFieldName(i), "shard", absl::StrCat(i));
  }
  printer->Print(
      "  onBuilt();\n"
      "  return result;\n"
      "}\n");
}

// What building does to a message whose values were parsed into it: its bits,
// which are the Builder's for fields with presence, immutable lists, and the
// state held in locals.
void MessageBuilderGenerator::GenerateFinishing(io::Printer* printer,
                                                bool oneofs) {
  absl::btree_map<int, uint32_t> presence;
  for (int i = 0; i < descriptor_->field_count(); ++i) {
    const FieldDescriptor* field = descriptor_->field(i);
    if (field->is_map() || !HasStaticParserBit(field)) continue;
    int index = field_generators_.get(field).GetBitIndex();
    presence[index / 32] |= 1u << (index % 32);
  }
  for (const auto& kv : presence) {
    printer->Print("result.$name$ |= $name$ & 0x$mask$;\n", "name",
                   GetBitFieldName(kv.first), "mask",
                   absl::StrCat(absl::Hex(kv.second, absl::kZeroPad8)));
  }
  for (int i = 0; i < descriptor_->field_count(); ++i) {
    const FieldDescriptor* field = descriptor_->field(i);
    const ImmutableFieldGenerator& generator = field_generators_.get(field);
    if (!field->is_repeated()) continue;
    auto vars = printer->WithVars(
        {{"name", context_->GetFieldGeneratorInfo(field)->name},
         {"cap", context_->GetFieldGeneratorInfo(field)->capitalized_name},
         {"bit", GenerateGetBit(generator.GetBitIndex())}});
    printer->Print(field->is_map()
                       ? "if ($bit$) {\n"
                         "  result.internalGet$cap$().makeImmutable();\n"
                         "}\n"
                       : "if (result.$name$_.isModifiable()) {\n"
                         "  result.$name$_.makeImmutable();\n"
                         "}\n");
  }
  printer->Print(
      "if (unknownFields != null) {\n"
      "  setUnknownFields(result, unknownFields.build());\n"
      "}\n");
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
  printer->Print(
      "boolean done = false;\n"
      "while (!done$pending$) {\n"
      "  int tag = input.readTag();\n",
      "pending", static_parser && HasPendingField(descriptor_)
                     ? " && pendingTag == 0" : "");
  printer->Print(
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
      static_parser
          ? "    default: {\n"
            "      if (com.google.protobuf.WireFormat.getTagWireType(tag)\n"
            "          == com.google.protobuf.WireFormat.WIRETYPE_END_GROUP) {\n"
            "        done = true;\n"
            "      } else {\n"
            "        unknownFields = mergeUnknownField(unknownFields, input, tag);\n"
            "      }\n"
            "      break;\n"
            "    } // default:\n"
          : "    default: {\n"
            "      if (!super.parseUnknownField(input, extensionRegistry, tag)) {\n"
            "        done = true; // was an endgroup tag\n"
            "      }\n"
            "      break;\n"
            "    } // default:\n");
  printer->Print(
      "  } // switch (tag)\n"
      "} // while (!done)\n");
}

void MessageBuilderGenerator::GenerateBuilderFieldParsingCases(
    io::Printer* printer, bool static_parser) {
  std::vector<const FieldDescriptor*> sorted_fields(
      SortFieldsByNumber(descriptor_));
  std::vector<const OneofDescriptor*> printed;
  for (int i = 0; i < descriptor_->field_count(); i++) {
    const FieldDescriptor* field = sorted_fields[i];
    if (static_parser && IsHostedAlternative(field)) {
      // Printed once, at the first of the alternatives it parses.
      const OneofDescriptor* oneof = field->real_containing_oneof();
      if (std::find(printed.begin(), printed.end(), oneof) == printed.end()) {
        printed.push_back(oneof);
        GenerateHostedAlternativesCase(printer, oneof);
      }
      continue;
    }
    GenerateBuilderFieldParsingCase(printer, field, static_parser);
    if (field->is_packable()) {
      GenerateBuilderPackedFieldParsingCase(printer, field, static_parser);
    }
  }
}

// The alternatives of a oneof that hosts them, which differ only in type,
// share a case in the static parser.
void MessageBuilderGenerator::GenerateHostedAlternativesCase(
    io::Printer* printer, const OneofDescriptor* oneof) {
  for (const FieldDescriptor* field : HostedAlternatives(oneof)) {
    printer->Print("case $tag$:\n", "tag",
                   absl::StrCat(static_cast<int32_t>(WireFormat::MakeTag(field))));
  }
  printer->Print(
      "{\n"
      "  if (!hosts$cap$(result, tag)) {\n"
      "    pendingTag = tag;\n"
      "    done = true;\n"
      "    break;\n"
      "  }\n"
      "  $value$Builder = parse$cap$(result, input, extensionRegistry, tag);\n"
      "  if ($value$Builder != null) {\n"
      "    pendingTag = -1;\n"
      "    done = true;\n"
      "  }\n"
      "  break;\n"
      "}\n",
      "cap", context_->GetOneofGeneratorInfo(oneof)->capitalized_name, "value",
      context_->GetOneofGeneratorInfo(oneof)->name);
}

std::vector<const FieldDescriptor*> MessageBuilderGenerator::HostedAlternatives(
    const OneofDescriptor* oneof) const {
  std::vector<const FieldDescriptor*> fields;
  for (const FieldDescriptor* field : SortFieldsByNumber(descriptor_)) {
    if (IsHostedAlternative(field) && field->real_containing_oneof() == oneof) {
      fields.push_back(field);
    }
  }
  return fields;
}

// The static parser's counterparts of a hosting oneof's Builder parse methods:
// whether it can host the alternative, the oneof's first value, of a type
// whose generated code can be hosted, and parsing it.
void MessageBuilderGenerator::GenerateHostedAlternativesMethods(
    io::Printer* printer, const OneofDescriptor* oneof) {
  std::vector<const FieldDescriptor*> fields = HostedAlternatives(oneof);
  auto vars = printer->WithVars(
      {{"cap", context_->GetOneofGeneratorInfo(oneof)->capitalized_name},
       {"value", context_->GetOneofGeneratorInfo(oneof)->name},
       {"result_type", name_resolver_->GetImmutableClassName(descriptor_)}});
  auto print_types = [&](absl::string_view body) {
    printer->Print("  switch (tag) {\n");
    for (size_t i = 0; i < fields.size(); ++i) {
      printer->Print(
          i + 1 < fields.size() ? "    case $tag$:\n" : "    default:\n", "tag",
          absl::StrCat(static_cast<int32_t>(WireFormat::MakeTag(fields[i]))));
      printer->Print(body, "type",
                     name_resolver_->GetImmutableClassName(
                         fields[i]->message_type()),
                     "break", i + 1 < fields.size() ? "      break;\n" : "");
    }
    printer->Print("  }\n");
  };
  printer->Print(
      "\n"
      "private static boolean hosts$cap$($result_type$ result, int tag) {\n"
      "  if (result.get$cap$Case().getNumber() != 0) {\n"
      "    return false;\n"
      "  }\n");
  print_types("      return parsesAlternatives($type$.parser());\n");
  printer->Print("}\n");
  printer->Print(
      "\n"
      "private static java.lang.Object parse$cap$(\n"
      "    $result_type$ result,\n"
      "    com.google.protobuf.CodedInputStream input,\n"
      "    com.google.protobuf.ExtensionRegistryLite extensionRegistry,\n"
      "    int tag)\n"
      "    throws java.io.IOException {\n"
      "  com.google.protobuf.Parser<? extends com.google.protobuf.MessageLite> parser;\n"
      "  java.lang.Object value;\n");
  print_types(
      "      parser = $type$.parser();\n"
      "      value = $type$.getDefaultInstance();\n"
      "$break$");
  // As the Builder, the case is set before the payload.
  printer->Print(
      "  result.$value$Case_ = tag >>> 3;\n"
      "  result.$value$_ = value;\n"
      "  final int oldLimit = input.pushLimitBeforeMessage();\n"
      "  try {\n"
      "    value = parseAlternative(parser, input, extensionRegistry);\n"
      "  } catch (com.google.protobuf.InvalidProtocolBufferException e) {\n"
      "    if (e.getUnfinishedMessage() != null) {\n"
      "      result.$value$_ = e.getUnfinishedMessage();\n"
      "    }\n"
      "    throw e;\n"
      "  }\n"
      "  input.popLimitAfterMessage(oldLimit);\n"
      "  if (value instanceof com.google.protobuf.Message.Builder) {\n"
      "    return value;\n"
      "  }\n"
      "  result.$value$_ = value;\n"
      "  return null;\n"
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
             GetJavaType(field) == JAVATYPE_MESSAGE &&
             !IsParsedAlternative(field)) {
    // Its Builder can hold state its message doesn't, so the Builder parses it.
    printer->Print(
        "pendingTag = tag;\n"
        "done = true;\n");
  } else {
    // Counterpart methods check for a repeat themselves, except for a closed
    // enum alternative's, which returns the unknown fields instead.
    const OneofDescriptor* oneof = field->real_containing_oneof();
    if (oneof != nullptr && GetJavaType(field) == JAVATYPE_ENUM &&
        !SupportUnknownEnumValue(field)) {
      std::string occurred = absl::StrCat(
          "result.get", context_->GetOneofGeneratorInfo(oneof)->capitalized_name,
          "Case().getNumber() != 0");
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
  // The Builder's bit for a singular field without presence only has building
  // copy its value, which the static parser puts in the message directly.
  // Handing over merges the message, which sets it for any value but the
  // default.
  std::string set_parsed_bit;
  if (!field->is_repeated() && field->real_containing_oneof() == nullptr &&
      (!static_parser || HasHasbit(field))) {
    set_parsed_bit = absl::StrCat(
        GenerateSetBit(field_generators_.get(field).GetBitIndex()), ";");
  }
  if (!static_parser) {
    return {
        {"set_parsed_bit", set_parsed_bit},
        {"ensure_mutable", absl::StrCat("ensure", cap, "IsMutable(")},
        {"mutable_map", absl::StrCat("internalGetMutable", cap, "()")},
        {"map_field", absl::StrCat("internalGet", cap, "()")},
        {"builder_on_changed", "onChanged();"},
        {"merge_unknown_varint", "mergeUnknownVarintField("},
        {"merge_unknown_length_delimited", "mergeUnknownLengthDelimitedField("},
        {"result", ""}};
  }
  absl::flat_hash_map<std::string, std::string> vars =
      field_generators_.get(field).StaticParsingCallVars();
  vars.insert(
      {{"result", "result."},
       {"set_parsed_bit", set_parsed_bit},
       {"builder_on_changed", ""},
       {"merge_unknown_varint",
        "unknownFields = mergeUnknownVarintField(unknownFields, "},
       {"merge_unknown_length_delimited",
        "unknownFields = mergeUnknownLengthDelimitedField(unknownFields, "}});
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
