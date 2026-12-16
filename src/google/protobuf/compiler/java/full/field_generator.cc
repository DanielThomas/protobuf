// Protocol Buffers - Google's data interchange format
// Copyright 2026 Google LLC
//
// Use of this source code is governed by a BSD-style
// license that can be found in the LICENSE file or at
// https://developers.google.com/open-source/licenses/bsd

#include "google/protobuf/compiler/java/full/field_generator.h"

#include "google/protobuf/compiler/java/context.h"
#include "google/protobuf/compiler/java/helpers.h"
#include "google/protobuf/compiler/java/name_resolver.h"
#include "google/protobuf/wire_format.h"
#include "absl/strings/str_cat.h"

namespace google {
namespace protobuf {
namespace compiler {
namespace java {

ImmutableFieldGenerator::ImmutableFieldGenerator(
    const FieldDescriptor* descriptor, int bit_index, Context* context)
    : descriptor_(descriptor),
      bit_index_(bit_index),
      context_(context),
      name_resolver_(context->GetNameResolver()) {}

bool ImmutableFieldGenerator::HasHasbit() const {
  return ::google::protobuf::compiler::java::HasHasbit(descriptor_);
}

void ImmutableFieldGenerator::GenerateStaticOneofParseMethod(
    io::Printer* printer, absl::string_view body, bool registry) const {
  auto vars = printer->WithVars(
      {{"tag", absl::StrCat(static_cast<int32_t>(
                   internal::WireFormat::MakeTag(descriptor_)))},
       {"set_message_bit", absl::StrCat("result.", GenerateSetBit(bit_index_))},
       {"registry",
        registry ? ",\n    com.google.protobuf.ExtensionRegistryLite extensionRegistry"
                 : ""}});
  printer->Print(variables_,
                 "\n"
                 "static int parse$capitalized_name$(\n"
                 "    $result_type$ result,\n"
                 "    com.google.protobuf.CodedInputStream input$registry$)\n"
                 "    throws java.io.IOException {\n"
                 "  if (result.get$oneof_capitalized_name$Case().getNumber() != 0) {\n"
                 "    return $tag$;\n"
                 "  }\n");
  printer->Indent();
  printer->Print(variables_, body);
  printer->Outdent();
  printer->Print(
      "  return 0;\n"
      "}\n");
}

bool ImmutableFieldGenerator::IsRealOneof() const {
  return ::google::protobuf::compiler::java::IsRealOneof(descriptor_);
}

}  // namespace java
}  // namespace compiler
}  // namespace protobuf
}  // namespace google
