/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/io/compression.h"
#include "core/io/marshalls.h"
#include "editor/export/gdscript_token_padding.h"
#include "modules/gdscript/gdscript_tokenizer_buffer.h"
#include "tests/test_macros.h"

namespace TestRAHTokenPadding {

using TokenBuffer = GDScriptTokenizerBuffer;

static const int FILE_HEADER = 12; // Magic, version, decompressed size.
static const int CONTENTS_HEADER = 16; // Identifier, constant, line and token counts.

static Vector<uint8_t> contents_of(const String &p_source) {
	return TokenBuffer::parse_code_string(p_source, TokenBuffer::COMPRESS_NONE).slice(FILE_HEADER);
}

/// Wraps contents in a GDSC v104 file, as the exporter does.
static Vector<uint8_t> pack(const Vector<uint8_t> &p_contents, bool p_compressed) {
	Vector<uint8_t> file = { 'G', 'D', 'S', 'C', 104, 0, 0, 0, 0, 0, 0, 0 };
	if (!p_compressed) {
		file.append_array(p_contents);
		return file;
	}
	encode_uint32(p_contents.size(), &file.write[8]);
	Vector<uint8_t> payload;
	payload.resize(Compression::get_max_compressed_buffer_size(p_contents.size(), Compression::MODE_ZSTD));
	const int64_t size = Compression::compress(payload.ptrw(), p_contents.ptr(), p_contents.size(), Compression::MODE_ZSTD);
	REQUIRE(size > 0);
	payload.resize(size);
	file.append_array(payload);
	return file;
}

/// Overwrites only NodePath alignment padding. Returns the number of padding bytes.
static int fill_padding(Vector<uint8_t> &r_contents, uint8_t p_fill) {
	uint8_t *data = r_contents.ptrw();
	const uint32_t identifiers = decode_uint32(data);
	const uint32_t constants = decode_uint32(data + 4);
	int pos = CONTENTS_HEADER;
	for (uint32_t i = 0; i < identifiers; i++) {
		pos += 4 + 4 * decode_uint32(data + pos);
	}
	int padding = 0;
	for (uint32_t i = 0; i < constants; i++) {
		Variant value;
		int length = 0;
		REQUIRE(decode_variant(value, data + pos, r_contents.size() - pos, &length, false) == OK);
		if (value.get_type() == Variant::NODE_PATH) {
			const NodePath path = value;
			int at = pos + 16; // Type, name count, subname count, flags.
			for (int j = 0; j < path.get_name_count() + path.get_subname_count(); j++) {
				at += 4 + decode_uint32(data + at);
				for (; at % 4; at++) {
					data[at] = p_fill;
					padding++;
				}
			}
			REQUIRE(at == pos + length);
		}
		pos += length;
	}
	return padding;
}

static void check_rejected(const Vector<uint8_t> &p_file) {
	Vector<uint8_t> file = p_file;
	ERR_PRINT_OFF;
	const Error error = normalize_gdscript_node_paths(file);
	ERR_PRINT_ON;
	CHECK(error != OK);
	CHECK_MESSAGE(bool(file == p_file), "A rejected file should be left alone.");
}

TEST_CASE("[RAH] Exported script NodePath padding is zeroed and nothing else changes") {
	const String source = U"extends Node\n"
						  U"const PATH := ^\"a/\u00E9/\u65E5:\u00F1:\u8A9E:x\"\n"
						  U"const TEXT := \"\u00A5Z\"\n" // Looks like dirty padding, but is data.
						  U"const NAME := &\"ab\"\n"
						  U"const ROOT := ^\"/root/ab:abc\"\n"
						  U"const NUMBER := 42\n"
						  U"const HALF := 0.5\n";
	const Vector<Variant> constants = {
		NodePath(U"a/\u00E9/\u65E5:\u00F1:\u8A9E:x"),
		String(U"\u00A5Z"),
		StringName("ab"),
		NodePath("/root/ab:abc"),
		42,
		0.5,
	};
	// The encoder may or may not write the padding itself, so set it explicitly.
	Vector<uint8_t> clean = contents_of(source);
	REQUIRE(clean.size() > CONTENTS_HEADER);
	REQUIRE(fill_padding(clean, 0) == 15); // 3+2+1 names, 2+1+3 subnames, then 0+2 and 1.

	for (const bool compressed : { false, true }) {
		CAPTURE(compressed);
		const Vector<uint8_t> expected = pack(clean, compressed);

		for (const uint8_t fill : { 0xa5, 0x5a }) {
			CAPTURE(fill);
			Vector<uint8_t> dirty = clean;
			REQUIRE(fill_padding(dirty, fill) == 15);
			Vector<uint8_t> file = pack(dirty, compressed);
			REQUIRE_FALSE(bool(file == expected));

			REQUIRE(normalize_gdscript_node_paths(file) == OK);
			CHECK(bool(file == expected));
			REQUIRE(normalize_gdscript_node_paths(file) == OK);
			CHECK_MESSAGE(bool(file == expected), "A second pass should change nothing.");

			TokenBuffer tokenizer;
			REQUIRE(tokenizer.set_code_buffer(file) == OK);
			REQUIRE(tokenizer.constants.size() == constants.size());
			for (int i = 0; i < constants.size(); i++) {
				CAPTURE(i);
				CHECK(tokenizer.constants[i].get_type() == constants[i].get_type());
				CHECK(bool(tokenizer.constants[i] == constants[i]));
			}
		}

		// Real exporter output, whatever its padding holds.
		Vector<uint8_t> exported = TokenBuffer::parse_code_string(source, compressed ? TokenBuffer::COMPRESS_ZSTD : TokenBuffer::COMPRESS_NONE);
		REQUIRE(normalize_gdscript_node_paths(exported) == OK);
		CHECK(bool(exported == expected));
	}
}

TEST_CASE("[RAH] Exported scripts without a NodePath keep their exact bytes") {
	for (const String &source : { String(), String(U"const TEXT := \"\u00A5Z\"\nconst NAME := &\"ab\"\nconst HALF := 0.5\n") }) {
		for (const TokenBuffer::CompressMode mode : { TokenBuffer::COMPRESS_NONE, TokenBuffer::COMPRESS_ZSTD }) {
			const Vector<uint8_t> original = TokenBuffer::parse_code_string(source, mode);
			Vector<uint8_t> file = original;
			REQUIRE(normalize_gdscript_node_paths(file) == OK);
			CHECK(bool(file == original));
		}
	}
}

TEST_CASE("[RAH] NodePath padding rejects malformed and truncated script files") {
	const Vector<uint8_t> contents = contents_of("^\"ab:c\"\n");
	REQUIRE(contents.size() > 48);

	for (const bool compressed : { false, true }) {
		CAPTURE(compressed);
		const Vector<uint8_t> valid = pack(contents, compressed);
		Vector<uint8_t> control = valid;
		REQUIRE(normalize_gdscript_node_paths(control) == OK);

		// Cut in the magic, the file header, and the contents header or compressed payload.
		for (const int size : { 0, 3, FILE_HEADER - 1, FILE_HEADER, FILE_HEADER + CONTENTS_HEADER - 1 }) {
			CAPTURE(size);
			check_rejected(valid.slice(0, size));
		}
		for (int i = 0; i < 4; i++) {
			CAPTURE(i);
			Vector<uint8_t> magic = valid;
			magic.write[i] ^= 0x20;
			check_rejected(magic);
		}
		for (const uint32_t version : { 0u, 103u, 105u }) {
			CAPTURE(version);
			Vector<uint8_t> other = valid;
			encode_uint32(version, &other.write[4]);
			check_rejected(other);
		}
	}

	const Vector<uint8_t> compressed = pack(contents, true);
	check_rejected(compressed.slice(0, compressed.size() - 1));
	for (const int delta : { -1, 1 }) {
		CAPTURE(delta);
		Vector<uint8_t> wrong_size = compressed;
		encode_uint32(contents.size() + delta, &wrong_size.write[8]);
		check_rejected(wrong_size);
	}
	Vector<uint8_t> not_compressed = pack(contents, false);
	encode_uint32(contents.size(), &not_compressed.write[8]);
	check_rejected(not_compressed);

	// The only constant ends at contents byte 48. Drop the last byte of its padding.
	Vector<uint8_t> cut_path = pack(contents.slice(0, 47), false);
	ERR_PRINT_OFF;
	const Error error = normalize_gdscript_node_paths(cut_path);
	ERR_PRINT_ON;
	CHECK(error != OK);
}

} // namespace TestRAHTokenPadding
