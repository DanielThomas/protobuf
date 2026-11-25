// Protocol Buffers - Google's data interchange format
// Copyright 2008 Google Inc.  All rights reserved.
//
// Use of this source code is governed by a BSD-style
// license that can be found in the LICENSE file or at
// https://developers.google.com/open-source/licenses/bsd

package com.google.protobuf;

import static com.google.common.truth.Truth.assertThat;
import static com.google.common.truth.Truth.assertWithMessage;
import static org.junit.Assert.assertThrows;

import com.google.protobuf.ExtensionRegistryLite.LazyExtensionMode;
import map_test.MapTestProto.TestMap;
import proto2_unittest.UnittestCustomOptions;
import proto2_unittest.UnittestOptimizeFor;
import proto2_unittest.UnittestOptimizeFor.TestOptimizedForSize;
import proto2_unittest.UnittestOptimizeFor.TestRequiredOptimizedForSize;
import proto2_unittest.UnittestProto;
import proto2_unittest.UnittestProto.ForeignMessage;
import proto2_unittest.UnittestProto.TestAllExtensions;
import proto2_unittest.UnittestProto.TestAllTypes;
import proto2_unittest.UnittestProto.TestEmptyMessage;
import proto2_unittest.UnittestProto.TestMergeException;
import proto2_unittest.UnittestProto.TestOneof2;
import proto2_unittest.UnittestProto.TestParsingMerge;
import proto2_unittest.UnittestProto.TestRequired;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.List;
import java.util.function.Supplier;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.junit.runners.Parameterized;
import org.junit.runners.Parameterized.Parameters;

/** Unit test for {@link Parser}. */
@RunWith(Parameterized.class)
public class ParserTest {

  @Parameters(name = "mode={0}")
  public static List<Object[]> data() {
    return Arrays.asList(
        new Object[][] {{LazyExtensionMode.EAGER}, {LazyExtensionMode.LAZY_VERIFY_ON_ACCESS}});
  }

  private final LazyExtensionMode mode;
  private LazyExtensionMode originalMode;

  @Before
  public void setUp() {
    originalMode = ExtensionRegistryLite.getLazyExtensionMode();
    ExtensionRegistryLite.setLazyExtensionMode(mode);
  }

  @After
  public void tearDown() {
    ExtensionRegistryLite.setLazyExtensionMode(originalMode);
  }

  public ParserTest(LazyExtensionMode mode) {
    this.mode = mode;
  }

  @Test
  public void testGeneratedMessageParserSingleton() throws Exception {
    for (int i = 0; i < 10; i++) {
      assertThat(TestUtil.getAllSet().getParserForType()).isEqualTo(TestAllTypes.parser());
    }
  }

  private void assertRoundTripEquals(MessageLite message, ExtensionRegistryLite registry)
      throws Exception {
    final byte[] data = message.toByteArray();
    final int offset = 20;
    final int length = data.length;
    final int padding = 30;
    Parser<? extends MessageLite> parser = message.getParserForType();
    assertMessageEquals(message, parser.parseFrom(data, registry));
    assertMessageEquals(
        message,
        parser.parseFrom(generatePaddingArray(data, offset, padding), offset, length, registry));
    assertMessageEquals(message, parser.parseFrom(message.toByteString(), registry));
    assertMessageEquals(message, parser.parseFrom(new ByteArrayInputStream(data), registry));
    assertMessageEquals(message, parser.parseFrom(CodedInputStream.newInstance(data), registry));
    assertMessageEquals(
        message, parser.parseFrom(message.toByteString().asReadOnlyByteBuffer(), registry));
  }

  @SuppressWarnings("unchecked")
  private void assertRoundTripEquals(MessageLite message) throws Exception {
    final byte[] data = message.toByteArray();
    final int offset = 20;
    final int length = data.length;
    final int padding = 30;

    Parser<MessageLite> parser = (Parser<MessageLite>) message.getParserForType();
    assertMessageEquals(message, parser.parseFrom(data));
    assertMessageEquals(
        message, parser.parseFrom(generatePaddingArray(data, offset, padding), offset, length));
    assertMessageEquals(message, parser.parseFrom(message.toByteString()));
    assertMessageEquals(message, parser.parseFrom(new ByteArrayInputStream(data)));
    assertMessageEquals(message, parser.parseFrom(CodedInputStream.newInstance(data)));
    assertMessageEquals(message, parser.parseFrom(message.toByteString().asReadOnlyByteBuffer()));
  }

  private void assertMessageEquals(MessageLite expected, MessageLite actual) throws Exception {
    if (expected instanceof Message) {
      assertThat(actual).isEqualTo(expected);
    } else {
      assertThat(actual.toByteString()).isEqualTo(expected.toByteString());
    }
  }

  private byte[] generatePaddingArray(byte[] data, int offset, int padding) {
    byte[] result = new byte[offset + data.length + padding];
    System.arraycopy(data, 0, result, offset, data.length);
    return result;
  }

  @Test
  public void testNormalMessage() throws Exception {
    assertRoundTripEquals(TestUtil.getAllSet());
  }

  @Test
  public void testParsePartial() throws Exception {
    assertParsePartial(TestRequired.parser(), TestRequired.newBuilder().setA(1).buildPartial());
  }

  private <T extends MessageLite> void assertParsePartial(Parser<T> parser, T partialMessage)
      throws Exception {
    final String errorString = "Should throw exceptions when the parsed message isn't initialized.";

    // parsePartialFrom should pass.
    byte[] data = partialMessage.toByteArray();
    assertThat(parser.parsePartialFrom(data)).isEqualTo(partialMessage);
    assertThat(parser.parsePartialFrom(partialMessage.toByteString())).isEqualTo(partialMessage);
    assertThat(parser.parsePartialFrom(new ByteArrayInputStream(data))).isEqualTo(partialMessage);
    assertThat(parser.parsePartialFrom(CodedInputStream.newInstance(data)))
        .isEqualTo(partialMessage);

    // parseFrom(ByteArray)
    try {
      parser.parseFrom(partialMessage.toByteArray());
      assertWithMessage(errorString).fail();
    } catch (InvalidProtocolBufferException e) {
      // pass.
    }

    // parseFrom(ByteString)
    try {
      parser.parseFrom(partialMessage.toByteString());
      assertWithMessage(errorString).fail();
    } catch (InvalidProtocolBufferException e) {
      // pass.
    }

    // parseFrom(InputStream)
    try {
      parser.parseFrom(new ByteArrayInputStream(partialMessage.toByteArray()));
      assertWithMessage(errorString).fail();
    } catch (IOException e) {
      // pass.
    }

    // parseFrom(CodedInputStream)
    try {
      parser.parseFrom(CodedInputStream.newInstance(partialMessage.toByteArray()));
      assertWithMessage(errorString).fail();
    } catch (IOException e) {
      // pass.
    }
  }

  @Test
  public void testParseExtensions() throws Exception {
    assertRoundTripEquals(TestUtil.getAllExtensionsSet(), TestUtil.getExtensionRegistry());
  }

  @Test
  public void testParsePacked() throws Exception {
    assertRoundTripEquals(TestUtil.getPackedSet());
    assertRoundTripEquals(TestUtil.getPackedExtensionsSet(), TestUtil.getExtensionRegistry());
  }

  @Test
  public void testParseDelimitedTo() throws Exception {
    // Write normal Message.
    TestAllTypes normalMessage = TestUtil.getAllSet();
    ByteArrayOutputStream output = new ByteArrayOutputStream();
    normalMessage.writeDelimitedTo(output);
    normalMessage.writeDelimitedTo(output);

    InputStream input = new ByteArrayInputStream(output.toByteArray());
    assertMessageEquals(normalMessage, normalMessage.getParserForType().parseDelimitedFrom(input));
    assertMessageEquals(normalMessage, normalMessage.getParserForType().parseDelimitedFrom(input));
  }

  @Test
  public void testParseUnknownFields() throws Exception {
    // All fields will be treated as unknown fields in emptyMessage.
    TestEmptyMessage emptyMessage = TestEmptyMessage.parseFrom(TestUtil.getAllSet().toByteString());
    assertThat(emptyMessage.toByteString()).isEqualTo(TestUtil.getAllSet().toByteString());
  }

  @Test
  public void testOptimizeForSize() throws Exception {
    TestOptimizedForSize.Builder builder = TestOptimizedForSize.newBuilder();
    builder.setI(12).setMsg(ForeignMessage.newBuilder().setC(34).build());
    builder.setExtension(TestOptimizedForSize.testExtension, 56);
    builder.setExtension(
        TestOptimizedForSize.testExtension2,
        TestRequiredOptimizedForSize.newBuilder().setX(78).build());

    TestOptimizedForSize message = builder.build();
    ExtensionRegistry registry = ExtensionRegistry.newInstance();
    UnittestOptimizeFor.registerAllExtensions(registry);

    assertRoundTripEquals(message, registry);
  }

  /** Helper method for {@link #testParsingMerge()}. */
  private void assertMessageMerged(TestAllTypes allTypes) throws Exception {
    assertThat(allTypes.getOptionalInt32()).isEqualTo(3);
    assertThat(allTypes.getOptionalInt64()).isEqualTo(2);
    assertThat(allTypes.getOptionalString()).isEqualTo("hello");
  }

  @Test
  public void testParsingMerge() throws Exception {
    // Build messages.
    TestAllTypes.Builder builder = TestAllTypes.newBuilder();
    TestAllTypes msg1 = builder.setOptionalInt32(1).build();
    builder.clear();
    TestAllTypes msg2 = builder.setOptionalInt64(2).build();
    builder.clear();
    TestAllTypes msg3 = builder.setOptionalInt32(3).setOptionalString("hello").build();

    // Build groups.
    TestParsingMerge.RepeatedFieldsGenerator.Group1 optionalG1 =
        TestParsingMerge.RepeatedFieldsGenerator.Group1.newBuilder().setField1(msg1).build();
    TestParsingMerge.RepeatedFieldsGenerator.Group1 optionalG2 =
        TestParsingMerge.RepeatedFieldsGenerator.Group1.newBuilder().setField1(msg2).build();
    TestParsingMerge.RepeatedFieldsGenerator.Group1 optionalG3 =
        TestParsingMerge.RepeatedFieldsGenerator.Group1.newBuilder().setField1(msg3).build();
    TestParsingMerge.RepeatedFieldsGenerator.Group2 repeatedG1 =
        TestParsingMerge.RepeatedFieldsGenerator.Group2.newBuilder().setField1(msg1).build();
    TestParsingMerge.RepeatedFieldsGenerator.Group2 repeatedG2 =
        TestParsingMerge.RepeatedFieldsGenerator.Group2.newBuilder().setField1(msg2).build();
    TestParsingMerge.RepeatedFieldsGenerator.Group2 repeatedG3 =
        TestParsingMerge.RepeatedFieldsGenerator.Group2.newBuilder().setField1(msg3).build();

    // Assign and serialize RepeatedFieldsGenerator.
    ByteString data =
        TestParsingMerge.RepeatedFieldsGenerator.newBuilder()
            .addField1(msg1)
            .addField1(msg2)
            .addField1(msg3)
            .addField2(msg1)
            .addField2(msg2)
            .addField2(msg3)
            .addField3(msg1)
            .addField3(msg2)
            .addField3(msg3)
            .addGroup1(optionalG1)
            .addGroup1(optionalG2)
            .addGroup1(optionalG3)
            .addGroup2(repeatedG1)
            .addGroup2(repeatedG2)
            .addGroup2(repeatedG3)
            .addExt1(msg1)
            .addExt1(msg2)
            .addExt1(msg3)
            .addExt2(msg1)
            .addExt2(msg2)
            .addExt2(msg3)
            .build()
            .toByteString();

    // Parse TestParsingMerge.
    ExtensionRegistry registry = ExtensionRegistry.newInstance();
    UnittestProto.registerAllExtensions(registry);
    TestParsingMerge parsingMerge = TestParsingMerge.parseFrom(data, registry);

    // Required and optional fields should be merged.
    assertMessageMerged(parsingMerge.getRequiredAllTypes());
    assertMessageMerged(parsingMerge.getOptionalAllTypes());
    assertMessageMerged(parsingMerge.getOptionalGroup().getOptionalGroupAllTypes());
    assertMessageMerged(parsingMerge.getExtension(TestParsingMerge.optionalExt));

    // Repeated fields should not be merged.
    assertThat(parsingMerge.getRepeatedAllTypesCount()).isEqualTo(3);
    assertThat(parsingMerge.getRepeatedGroupCount()).isEqualTo(3);
    assertThat(parsingMerge.getExtensionCount(TestParsingMerge.repeatedExt)).isEqualTo(3);
  }

  @Test
  public void testParsingMergeAtInputBoundary() throws Exception {
    TestAllTypes first = TestAllTypes.newBuilder().setOptionalInt32(1).build();
    TestAllTypes second = TestAllTypes.newBuilder().setOptionalInt64(2).build();
    TestAllTypes merged = first.toBuilder().mergeFrom(second).build();
    for (boolean group : new boolean[] {false, true}) {
      TestParsingMerge.RepeatedFieldsGenerator.Builder wire =
          TestParsingMerge.RepeatedFieldsGenerator.newBuilder()
              .addField1(TestAllTypes.getDefaultInstance());
      TestParsingMerge.Builder expected =
          TestParsingMerge.newBuilder().setRequiredAllTypes(TestAllTypes.getDefaultInstance());
      if (group) {
        wire.addGroup1(
                TestParsingMerge.RepeatedFieldsGenerator.Group1.newBuilder().setField1(first))
            .addGroup1(
                TestParsingMerge.RepeatedFieldsGenerator.Group1.newBuilder().setField1(second));
        expected.setOptionalGroup(
            TestParsingMerge.OptionalGroup.newBuilder().setOptionalGroupAllTypes(merged));
      } else {
        wire.addField2(first).addField2(second);
        expected.setOptionalAllTypes(merged);
      }
      byte[] data = wire.build().toByteArray();
      for (boolean limited : new boolean[] {false, true}) {
        byte[] bytes = limited ? Arrays.copyOf(data, data.length + 2) : data;
        if (limited) {
          bytes[data.length] = 8;
          bytes[data.length + 1] = 7;
        }
        ByteBuffer direct = ByteBuffer.allocateDirect(bytes.length);
        direct.put(bytes).flip();
        for (CodedInputStream input :
            Arrays.asList(
                CodedInputStream.newInstance(bytes),
                CodedInputStream.newInstance(ByteBuffer.wrap(bytes).asReadOnlyBuffer()),
                CodedInputStream.newInstance(direct),
                CodedInputStream.newInstance(new ByteArrayInputStream(bytes), 1))) {
          int oldLimit = limited ? input.pushLimit(data.length) : 0;
          assertThat(TestParsingMerge.parseFrom(input)).isEqualTo(expected.build());
          assertThat(input.getLastTag()).isEqualTo(0);
          if (limited) {
            input.popLimit(oldLimit);
            assertThat(input.readTag()).isEqualTo(8);
            assertThat(input.readInt32()).isEqualTo(7);
          }
          assertThat(input.isAtEnd()).isTrue();
        }
      }
    }
  }

  @Test
  public void testUnfinishedMessageOmitsMessageEndedByEndGroupTag() throws Exception {
    ByteArrayOutputStream bytes = new ByteArrayOutputStream();
    CodedOutputStream output = CodedOutputStream.newInstance(bytes);
    output.writeTag(
        TestAllTypes.OPTIONAL_NESTED_MESSAGE_FIELD_NUMBER, WireFormat.WIRETYPE_LENGTH_DELIMITED);
    output.writeUInt32NoTag(1);
    output.writeTag(1, WireFormat.WIRETYPE_END_GROUP);
    output.flush();
    byte[] data = bytes.toByteArray();

    InvalidProtocolBufferException e =
        assertThrows(InvalidProtocolBufferException.class, () -> TestAllTypes.parseFrom(data));
    assertThat(((TestAllTypes) e.getUnfinishedMessage()).hasOptionalNestedMessage()).isFalse();
  }

  @Test
  public void testUnfinishedMessageKeepsMapEntries() throws Exception {
    TestMap map = TestMap.newBuilder().putInt32ToInt32Field(1, 10).build();
    // Followed by the tag of another entry, without its length.
    byte[] data = Arrays.copyOf(map.toByteArray(), map.getSerializedSize() + 1);
    data[data.length - 1] =
        (byte) WireFormat.makeTag(
            TestMap.INT32_TO_INT32_FIELD_FIELD_NUMBER, WireFormat.WIRETYPE_LENGTH_DELIMITED);

    InvalidProtocolBufferException e =
        assertThrows(InvalidProtocolBufferException.class, () -> TestMap.parseFrom(data));
    assertThat(e.getUnfinishedMessage()).isEqualTo(map);
  }

  @Test
  public void testUnfinishedOneofStringFailingUtf8CheckMatchesBuilder() throws Exception {
    byte[] data =
        UnknownFieldSet.newBuilder()
            .addField(
                proto3_unittest.UnittestProto3.TestAllTypes.ONEOF_STRING_FIELD_NUMBER,
                UnknownFieldSet.Field.newBuilder()
                    .addLengthDelimited(ByteString.copyFrom(new byte[] {(byte) 0xff}))
                    .build())
            .build()
            .toByteArray();
    proto3_unittest.UnittestProto3.TestAllTypes.Builder builder =
        proto3_unittest.UnittestProto3.TestAllTypes.newBuilder();

    assertThrows(InvalidProtocolBufferException.class, () -> builder.mergeFrom(data));
    InvalidProtocolBufferException e =
        assertThrows(
            InvalidProtocolBufferException.class,
            () -> proto3_unittest.UnittestProto3.TestAllTypes.parseFrom(data));
    // Only the case is compared, as getting the value fails when the Builder has set the case
    // but not the string.
    assertThat(
            ((proto3_unittest.UnittestProto3.TestAllTypes) e.getUnfinishedMessage())
                .getOneofFieldCase())
        .isEqualTo(builder.getOneofFieldCase());
  }

  @Test
  public void testUnfinishedOneofStringAfterMessageFailingUtf8CheckMatchesBuilder()
      throws Exception {
    byte[] data =
        proto3_unittest.UnittestProto3.TestAllTypes.newBuilder()
            .setOneofNestedMessage(
                proto3_unittest.UnittestProto3.TestAllTypes.NestedMessage.newBuilder().setBb(1))
            .build()
            .toByteString()
            .concat(
                UnknownFieldSet.newBuilder()
                    .addField(
                        proto3_unittest.UnittestProto3.TestAllTypes.ONEOF_STRING_FIELD_NUMBER,
                        UnknownFieldSet.Field.newBuilder()
                            .addLengthDelimited(ByteString.copyFrom(new byte[] {(byte) 0xff}))
                            .build())
                    .build()
                    .toByteString())
            .toByteArray();
    proto3_unittest.UnittestProto3.TestAllTypes.Builder builder =
        proto3_unittest.UnittestProto3.TestAllTypes.newBuilder();

    assertThrows(InvalidProtocolBufferException.class, () -> builder.mergeFrom(data));
    InvalidProtocolBufferException e =
        assertThrows(
            InvalidProtocolBufferException.class,
            () -> proto3_unittest.UnittestProto3.TestAllTypes.parseFrom(data));
    // The Builder held the message in its field builder, not the oneof's value, so the value may
    // be missing when the case has changed but the string failed.
    proto3_unittest.UnittestProto3.TestAllTypes unfinished =
        (proto3_unittest.UnittestProto3.TestAllTypes) e.getUnfinishedMessage();
    assertThat(outcome(unfinished::getOneofString))
        .isEqualTo(outcome(() -> builder.buildPartial().getOneofString()));
  }

  private static String outcome(Supplier<?> getter) {
    try {
      return "value " + getter.get();
    } catch (RuntimeException e) {
      return e.getClass().getName();
    }
  }

  @Test
  public void testExceptionWhenMergingExtendedMessagesMissingRequiredFields() throws Exception {
    // create a TestMergeException message (missing required fields) that looks like
    //   all_extensions {
    //     [TestRequired.single] {
    //     }
    //   }
    TestMergeException.Builder message = TestMergeException.newBuilder();
    message
        .getAllExtensionsBuilder()
        .setExtension(TestRequired.single, TestRequired.newBuilder().setA(1).buildPartial());
    ByteString byteString = message.buildPartial().toByteString();

    // duplicate the bytestring to make the `all_extensions` field repeat twice, so that it will
    // need merging when parsing back
    ByteString duplicatedByteString = byteString.concat(byteString);

    byte[] bytes = duplicatedByteString.toByteArray();
    ExtensionRegistry registry = ExtensionRegistry.newInstance();
    UnittestProto.registerAllExtensions(registry);

    // `parseFrom` should throw InvalidProtocolBufferException, not UninitializedMessageException,
    // for each of the 5 possible input types:

    if (mode == LazyExtensionMode.EAGER) {
      // parseFrom(ByteString)
      Throwable thrown =
          assertThrows(
              InvalidProtocolBufferException.class,
              () -> TestMergeException.parseFrom(duplicatedByteString, registry));
      assertThat(thrown).hasMessageThat().contains("Message missing required fields");

      // parseFrom(ByteArray)
      thrown =
          assertThrows(
              InvalidProtocolBufferException.class,
              () -> TestMergeException.parseFrom(bytes, registry));
      assertThat(thrown).hasMessageThat().contains("Message missing required fields");

      // parseFrom(InputStream)
      thrown =
          assertThrows(
              InvalidProtocolBufferException.class,
              () -> TestMergeException.parseFrom(new ByteArrayInputStream(bytes), registry));
      assertThat(thrown).hasMessageThat().contains("Message missing required fields");

      // parseFrom(CodedInputStream)
      thrown =
          assertThrows(
              InvalidProtocolBufferException.class,
              () -> TestMergeException.parseFrom(CodedInputStream.newInstance(bytes), registry));
      assertThat(thrown).hasMessageThat().contains("Message missing required fields");

      // parseFrom(ByteBuffer)
      thrown =
          assertThrows(
              InvalidProtocolBufferException.class,
              () ->
                  TestMergeException.parseFrom(
                      duplicatedByteString.asReadOnlyByteBuffer(), registry));
      assertThat(thrown).hasMessageThat().contains("Message missing required fields");
    } else {
      // parseFrom(ByteString)
      TestAllExtensions result1 =
          TestMergeException.parseFrom(duplicatedByteString, registry).getAllExtensions();
      assertThat(result1.getExtension(TestRequired.single).getA()).isEqualTo(1);
      assertThat(result1.getExtension(TestRequired.single).hasB()).isFalse();
      assertThat(result1.getExtension(TestRequired.single).hasC()).isFalse();

      // parseFrom(ByteArray)
      TestAllExtensions result2 = TestMergeException.parseFrom(bytes, registry).getAllExtensions();
      assertThat(result2.getExtension(TestRequired.single).getA()).isEqualTo(1);
      assertThat(result2.getExtension(TestRequired.single).hasB()).isFalse();
      assertThat(result2.getExtension(TestRequired.single).hasC()).isFalse();

      // parseFrom(InputStream)
      TestAllExtensions result3 =
          TestMergeException.parseFrom(new ByteArrayInputStream(bytes), registry)
              .getAllExtensions();
      assertThat(result3.getExtension(TestRequired.single).getA()).isEqualTo(1);
      assertThat(result3.getExtension(TestRequired.single).hasB()).isFalse();
      assertThat(result3.getExtension(TestRequired.single).hasC()).isFalse();

      // parseFrom(CodedInputStream)
      TestAllExtensions result4 =
          TestMergeException.parseFrom(CodedInputStream.newInstance(bytes), registry)
              .getAllExtensions();
      assertThat(result4.getExtension(TestRequired.single).getA()).isEqualTo(1);
      assertThat(result4.getExtension(TestRequired.single).hasB()).isFalse();
      assertThat(result4.getExtension(TestRequired.single).hasC()).isFalse();

      // parseFrom(ByteBuffer)
      TestAllExtensions result5 =
          TestMergeException.parseFrom(duplicatedByteString.asReadOnlyByteBuffer(), registry)
              .getAllExtensions();
      assertThat(result5.getExtension(TestRequired.single).getA()).isEqualTo(1);
      assertThat(result5.getExtension(TestRequired.single).hasB()).isFalse();
      assertThat(result5.getExtension(TestRequired.single).hasC()).isFalse();
    }
  }

  @Test
  public void testParseDelimitedFrom_firstByteInterrupted_preservesCause() {
    try {
      TestAllTypes.parseDelimitedFrom(
          new InputStream() {
            @Override
            public int read() throws IOException {
              throw new InterruptedIOException();
            }
          });
      assertWithMessage("Expected InterruptedIOException").fail();
    } catch (Exception e) {
      assertThat(e.getClass()).isEqualTo(InterruptedIOException.class);
    }
  }

  @Test
  public void testParseDelimitedFrom_secondByteInterrupted_preservesCause() {
    try {
      TestAllTypes.parseDelimitedFrom(
          new InputStream() {
            private int i;

            @Override
            public int read() throws IOException {
              switch (i++) {
                case 0:
                  return 1;
                case 1:
                  throw new InterruptedIOException();
                default:
                  throw new AssertionError();
              }
            }
          });
      assertWithMessage("Expected InterruptedIOException").fail();
    } catch (Exception e) {
      assertThat(e.getClass()).isEqualTo(InterruptedIOException.class);
    }
  }

  @Test
  public void testMessageWithExtensionsParseFromBytes() throws Exception {
    TestParsingMerge.Builder builder = TestParsingMerge.newBuilder();
    ExtensionRegistry registry = ExtensionRegistry.newInstance();
    UnittestProto.registerAllExtensions(registry);
    builder
        .setExtension(
            TestParsingMerge.optionalExt, TestAllTypes.newBuilder().setOptionalInt32(1).build())
        .mergeFrom(
            TestParsingMerge.newBuilder()
                .setExtension(
                    TestParsingMerge.optionalExt,
                    TestAllTypes.newBuilder().setOptionalInt32(2).build())
                .buildPartial()
                .toByteString(),
            registry);

    assertThat(builder.getExtension(TestParsingMerge.optionalExt).getOptionalInt32()).isEqualTo(2);
  }

  // Test that custom options are eagerly parsed by verifying that an invalid tag in the extension
  // payload throws an exception.
  @Test
  public void testCustomOptionEagerlyParsed() throws Exception {
    LazyExtensionMode originalMode = ExtensionRegistryLite.getLazyExtensionMode();
    ExtensionRegistryLite.setLazyExtensionMode(LazyExtensionMode.LAZY_VERIFY_ON_ACCESS);
    int fieldNumber = UnittestCustomOptions.complexOpt1.getNumber();
    int extensionTag = (fieldNumber << 3) | 2; // WireFormat.WIRETYPE_LENGTH_DELIMITED
    ByteArrayOutputStream output = new ByteArrayOutputStream();
    CodedOutputStream codedOutput = CodedOutputStream.newInstance(output);
    codedOutput.writeUInt32NoTag(extensionTag);
    codedOutput.writeUInt32NoTag(1); // Length = 1 byte
    codedOutput.writeRawByte((byte) 0); // 0 is an invalid varint tag in protobuf payload
    codedOutput.flush();
    byte[] invalidPayload = output.toByteArray();
    ExtensionRegistryLite registry = ExtensionRegistryLite.newInstance();
    registry.add(UnittestCustomOptions.complexOpt1);

    Throwable thrown =
        assertThrows(
            InvalidProtocolBufferException.class,
            () -> DescriptorProtos.MessageOptions.parseFrom(invalidPayload, registry));

    assertThat(thrown).hasMessageThat().contains("invalid tag");
    ExtensionRegistryLite.setLazyExtensionMode(originalMode);
  }

  private static final byte[] MISSING_REQUIRED_EXTENSION_BYTES =
      createMissingRequiredExtensionBytes();

  private static byte[] createMissingRequiredExtensionBytes() {
    TestMergeException.Builder message = TestMergeException.newBuilder();
    message
        .getAllExtensionsBuilder()
        .setExtension(TestRequired.single, TestRequired.newBuilder().setA(1).buildPartial());
    ByteString byteString = message.buildPartial().toByteString();
    return byteString.concat(byteString).toByteArray();
  }

  @Test
  public void testLazyExtensionsOverride_true_doesNotThrow() throws Exception {
    ExtensionRegistry registry = ExtensionRegistry.newInstance();
    UnittestProto.registerAllExtensions(registry);

    // Should pass without throwing exception when overridden to lazy
    TestMergeException result =
        TestMergeException.parseFrom(
            MISSING_REQUIRED_EXTENSION_BYTES, registry.withLazyExtensionsOverride(true));
    assertThat(result).isNotNull();
  }

  @Test
  public void testLazyExtensionsOverride_false_throwsException() throws Exception {
    ExtensionRegistry registry = ExtensionRegistry.newInstance();
    UnittestProto.registerAllExtensions(registry);

    // Should throw exception when overridden to eager
    assertThrows(
        InvalidProtocolBufferException.class,
        () ->
            TestMergeException.parseFrom(
                MISSING_REQUIRED_EXTENSION_BYTES, registry.withLazyExtensionsOverride(false)));
  }

  @Test
  public void testUnknownClosedEnumAlternativeIsUnknownField() throws Exception {
    UnknownFieldSet unknown =
        UnknownFieldSet.newBuilder()
            .addField(6, UnknownFieldSet.Field.newBuilder().addVarint(99).build())
            .build();

    TestOneof2 parsed =
        TestOneof2.parseFrom(TestEmptyMessage.newBuilder().setUnknownFields(unknown).build().toByteString());

    assertThat(parsed.hasFooEnum()).isFalse();
    assertThat(parsed.getUnknownFields()).isEqualTo(unknown);
  }

  @Test
  public void testParseExceptionThrownByInputStreamIsUnwrapped() {
    IOException cause = new IOException("cause");
    InputStream input =
        new InputStream() {
          @Override
          public int read() throws IOException {
            throw new InvalidProtocolBufferException("thrown", cause);
          }

          @Override
          public int read(byte[] b, int off, int len) throws IOException {
            throw new InvalidProtocolBufferException("thrown", cause);
          }
        };

    InvalidProtocolBufferException e =
        assertThrows(
            InvalidProtocolBufferException.class, () -> TestAllTypes.parser().parseFrom(input));

    assertThat(e).hasMessageThat().isEqualTo("cause");
    assertThat(e).hasCauseThat().isSameInstanceAs(cause);
  }
}
