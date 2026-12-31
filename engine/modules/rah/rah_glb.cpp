/**************************************************************************/
/*  rah_glb.cpp                                                           */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_glb.h"

#include "core/io/image.h"
#include "core/io/json.h"
#include "core/io/marshalls.h"

namespace {
// Limits. The file cap is a backstop; callers apply their own smaller cap.
const int64_t MAX_FILE_BYTES = 64 * 1024 * 1024;
const int MAX_JSON_DEPTH = 64;
const int MAX_IMAGES = 32;
const uint32_t MAX_IMAGE_SIDE = 4096;
const uint64_t MAX_TOTAL_PIXELS = 4096ull * 4096ull;

struct View {
	uint32_t offset = 0;
	uint32_t length = 0;
};

// Reads a whole number in [0, p_limit). JSON numbers may arrive as int or float.
bool whole(const Variant &p_value, double p_limit, uint32_t &r_value) {
	if (p_value.get_type() != Variant::INT && p_value.get_type() != Variant::FLOAT) { return false; }
	const double number = p_value;
	if (!(number >= 0 && number < p_limit) || number != Math::floor(number)) { return false; }
	r_value = uint32_t(number);
	return true;
}

// An optional top-level array whose items must all be objects.
bool objects(const Dictionary &p_model, const String &p_key, Array &r_items) {
	r_items = Array();
	if (!p_model.has(p_key)) { return true; }
	if (p_model[p_key].get_type() != Variant::ARRAY) { return false; }
	r_items = p_model[p_key];
	for (int i = 0; i < r_items.size(); i++) {
		if (r_items[i].get_type() != Variant::DICTIONARY) { return false; }
	}
	return true;
}

// An optional index property that must point into a list of p_count items.
bool optional_index(const Dictionary &p_owner, const String &p_key, int p_count) {
	uint32_t index = 0;
	return !p_owner.has(p_key) || whole(p_owner[p_key], p_count, index);
}

// Rejects URIs and extensions anywhere in the document. "extras" is free-form
// application data, so it is not searched.
bool self_contained(const Variant &p_value, int p_depth) {
	if (p_depth > MAX_JSON_DEPTH) { return false; }
	if (p_value.get_type() == Variant::ARRAY) {
		const Array items = p_value;
		for (int i = 0; i < items.size(); i++) {
			if (!self_contained(items[i], p_depth + 1)) { return false; }
		}
	} else if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary object = p_value;
		const Array keys = object.keys();
		for (int i = 0; i < keys.size(); i++) {
			const String key = keys[i];
			if (key == "uri" || key == "extensions" || key == "extensionsUsed" || key == "extensionsRequired") { return false; }
			if (key != "extras" && !self_contained(object[keys[i]], p_depth + 1)) { return false; }
		}
	}
	return true;
}

bool png_size(const uint8_t *p_data, uint32_t p_size, uint32_t &r_width, uint32_t &r_height) {
	static const uint8_t signature[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	if (p_size < 33 || memcmp(p_data, signature, 8) || memcmp(p_data + 8, "\0\0\0\rIHDR", 8)) { return false; }
	r_width = uint32_t(p_data[16]) << 24 | p_data[17] << 16 | p_data[18] << 8 | p_data[19];
	r_height = uint32_t(p_data[20]) << 24 | p_data[21] << 16 | p_data[22] << 8 | p_data[23];
	return true;
}

// Walks the marker segments up to the first frame header.
bool jpeg_size(const uint8_t *p_data, uint32_t p_size, uint32_t &r_width, uint32_t &r_height) {
	if (p_size < 4 || p_data[0] != 0xff || p_data[1] != 0xd8) { return false; }
	uint32_t at = 2;
	while (at + 4 <= p_size) {
		if (p_data[at] != 0xff) { return false; }
		const uint8_t marker = p_data[at + 1];
		if (marker == 0xff) { // Fill byte.
			at++;
			continue;
		}
		if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) {
			at += 2;
			continue;
		}
		if (marker == 0xd9 || marker == 0xda) { return false; } // Image data before any frame header.
		const uint32_t length = uint32_t(p_data[at + 2]) << 8 | p_data[at + 3];
		if (length < 2 || length > p_size - at - 2) { return false; }
		if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
			if (length < 7) { return false; }
			r_height = uint32_t(p_data[at + 5]) << 8 | p_data[at + 6];
			r_width = uint32_t(p_data[at + 7]) << 8 | p_data[at + 8];
			return true;
		}
		at += 2 + length;
	}
	return false;
}

// Header checks come first so an oversized image is never decoded.
bool image_loads(const PackedByteArray &p_bytes, uint32_t p_begin, uint32_t p_length, bool p_png, uint64_t &r_pixels) {
	const uint8_t *data = p_bytes.ptr() + p_begin;
	uint32_t width = 0;
	uint32_t height = 0;
	if (!(p_png ? png_size(data, p_length, width, height) : jpeg_size(data, p_length, width, height))) { return false; }
	if (!width || !height || width > MAX_IMAGE_SIDE || height > MAX_IMAGE_SIDE) { return false; }
	r_pixels += uint64_t(width) * height;
	if (r_pixels > MAX_TOTAL_PIXELS) { return false; }
	const PackedByteArray encoded = p_bytes.slice(p_begin, p_begin + p_length);
	Ref<Image> image;
	image.instantiate();
	const Error error = p_png ? image->load_png_from_buffer(encoded) : image->load_jpg_from_buffer(encoded);
	return error == OK && !image->is_empty() && uint32_t(image->get_width()) == width && uint32_t(image->get_height()) == height;
}

bool texture_reference(const Dictionary &p_owner, const String &p_key, int p_textures) {
	if (!p_owner.has(p_key)) { return true; }
	if (p_owner[p_key].get_type() != Variant::DICTIONARY) { return false; }
	const Dictionary info = p_owner[p_key];
	uint32_t index = 0;
	return whole(info.get("index", Variant()), p_textures, index);
}
} // namespace

bool rah_validate_glb(const PackedByteArray &p_bytes) {
	if (p_bytes.size() < 32 || p_bytes.size() > MAX_FILE_BYTES) { return false; }
	const uint8_t *data = p_bytes.ptr();
	const uint32_t size = p_bytes.size();

	// Container: header, one JSON chunk, one BIN chunk, nothing after.
	if (decode_uint32(data) != 0x46546c67 || decode_uint32(data + 4) != 2 ||
			decode_uint32(data + 8) != size || decode_uint32(data + 16) != 0x4e4f534a) { return false; }
	const uint32_t len = decode_uint32(data + 12);
	if (len > size - 32 || len % 4 || decode_uint32(data + 20 + len) != size - 28 - len ||
			decode_uint32(data + 24 + len) != 0x004e4942) { return false; }
	const uint32_t bin = 28 + len;
	const uint32_t payload = size - bin;

	JSON json;
	if (json.parse(String::utf8((const char *)data + 20, len)) != OK || json.get_data().get_type() != Variant::DICTIONARY) { return false; }
	const Dictionary model = json.get_data();
	if (model.get("asset", Variant()).get_type() != Variant::DICTIONARY ||
			Dictionary(model["asset"]).get("version", "") != Variant("2.0") || !self_contained(model, 0)) { return false; }

	// The single buffer is the BIN chunk, which may carry up to 3 padding bytes.
	Array buffers;
	if (!objects(model, "buffers", buffers) || buffers.size() != 1) { return false; }
	uint32_t buffer_length = 0;
	if (!whole(Dictionary(buffers[0]).get("byteLength", Variant()), double(payload) + 1, buffer_length) ||
			uint64_t(buffer_length) + 3 < payload) { return false; }

	Array view_items;
	if (!objects(model, "bufferViews", view_items)) { return false; }
	Vector<View> views;
	views.resize(view_items.size());
	for (int i = 0; i < view_items.size(); i++) {
		const Dictionary item = view_items[i];
		View view;
		uint32_t buffer = 0;
		if (!whole(item.get("buffer", Variant()), 1, buffer) ||
				!whole(item.get("byteOffset", 0), double(buffer_length) + 1, view.offset) ||
				!whole(item.get("byteLength", Variant()), double(buffer_length) + 1, view.length) ||
				!view.length || view.length > buffer_length - view.offset) { return false; }
		views.write[i] = view;
	}

	Array accessors;
	if (!objects(model, "accessors", accessors)) { return false; }
	for (int i = 0; i < accessors.size(); i++) {
		if (!optional_index(accessors[i], "bufferView", views.size())) { return false; }
	}

	Array images;
	if (!objects(model, "images", images) || images.size() > MAX_IMAGES) { return false; }
	uint64_t pixels = 0;
	for (int i = 0; i < images.size(); i++) {
		const Dictionary image = images[i];
		const Variant mime = image.get("mimeType", Variant());
		uint32_t view = 0;
		if (mime.get_type() != Variant::STRING || (String(mime) != "image/png" && String(mime) != "image/jpeg") ||
				!whole(image.get("bufferView", Variant()), views.size(), view) ||
				!image_loads(p_bytes, bin + views[view].offset, views[view].length, String(mime) == "image/png", pixels)) { return false; }
	}

	Array samplers;
	Array textures;
	if (!objects(model, "samplers", samplers) || !objects(model, "textures", textures)) { return false; }
	for (int i = 0; i < textures.size(); i++) {
		const Dictionary texture = textures[i];
		uint32_t source = 0;
		if (!whole(texture.get("source", Variant()), images.size(), source) ||
				!optional_index(texture, "sampler", samplers.size())) { return false; }
	}

	Array materials;
	if (!objects(model, "materials", materials)) { return false; }
	for (int i = 0; i < materials.size(); i++) {
		const Dictionary material = materials[i];
		if (!texture_reference(material, "normalTexture", textures.size()) ||
				!texture_reference(material, "occlusionTexture", textures.size()) ||
				!texture_reference(material, "emissiveTexture", textures.size())) { return false; }
		if (material.has("pbrMetallicRoughness")) {
			if (material["pbrMetallicRoughness"].get_type() != Variant::DICTIONARY) { return false; }
			const Dictionary pbr = material["pbrMetallicRoughness"];
			if (!texture_reference(pbr, "baseColorTexture", textures.size()) ||
					!texture_reference(pbr, "metallicRoughnessTexture", textures.size())) { return false; }
		}
	}

	Array meshes;
	if (!objects(model, "meshes", meshes)) { return false; }
	for (int i = 0; i < meshes.size(); i++) {
		Array primitives;
		if (!objects(meshes[i], "primitives", primitives)) { return false; }
		for (int j = 0; j < primitives.size(); j++) {
			if (!optional_index(primitives[j], "material", materials.size())) { return false; }
		}
	}
	return true;
}
