// JSON framing metadata. Messages retain their original bytes for the relay.
#pragma once

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace rah_json {

enum class Type { null_value, string, number, boolean, object, array };

struct Value {
	Type type = Type::null_value;
	std::string text; // Decoded UTF-8 for strings; original spelling for numbers.
	bool boolean = false;
	size_t begin = 0;
	size_t end = 0;
};

struct Id {
	Type type = Type::null_value;
	std::string text;
	double number = 0;

	bool operator<(const Id &other) const {
		if (type != other.type) {
			return type < other.type;
		}
		return type == Type::number ? number < other.number : text < other.text;
	}
	bool operator==(const Id &other) const {
		return !(*this < other) && !(other < *this);
	}
};

enum class Kind { invalid, request, notification, response };

struct Message {
	// The line is exactly one JSON value by the strict grammar below, whatever its type.
	bool well_formed = false;
	Type root = Type::null_value;
	// The line is one JSON object.
	bool valid = false;
	// True when any JSON object in the message (top-level or nested) repeats a member name.
	bool duplicate_fields = false;
	Kind kind = Kind::invalid;
	std::string method;
	std::optional<Id> id;
	size_t id_begin = 0;
	size_t id_end = 0;
	bool success = false;
	bool handshake_ok = false;
	bool bridge_control = false;
	// A launcher-only line (call deadline, replay sandbox control, or anything that carries
	// the session secret); never relayed.
	bool private_control = false;
	// Some top-level name starts with "rah_". Those names belong to the launcher and its
	// sandbox, so a client message that uses one is never relayed.
	bool reserved = false;
	std::optional<unsigned long long> bridge_query;
};

class Parser {
	const std::string &s;
	size_t pos = 0;
	std::map<std::string, Value> fields;
	bool duplicate_fields = false;

	void whitespace() {
		while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
			++pos;
		}
	}
	bool take(char c) {
		if (pos == s.size() || s[pos] != c) {
			return false;
		}
		++pos;
		return true;
	}
	bool hex4(unsigned &out) {
		out = 0;
		for (int i = 0; i < 4; ++i) {
			if (pos == s.size()) {
				return false;
			}
			const char c = s[pos++];
			unsigned n;
			if (c >= '0' && c <= '9') { n = c - '0'; }
			else if (c >= 'a' && c <= 'f') { n = c - 'a' + 10; }
			else if (c >= 'A' && c <= 'F') { n = c - 'A' + 10; }
			else { return false; }
			out = out * 16 + n;
		}
		return true;
	}
	static void utf8(std::string &out, unsigned cp) {
		if (cp < 0x80) { out.push_back(static_cast<char>(cp)); }
		else if (cp < 0x800) {
			out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
			out.push_back(static_cast<char>(0x80 | (cp & 63)));
		} else {
			if (cp >= 0x10000) {
				out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
				out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 63)));
			} else { out.push_back(static_cast<char>(0xe0 | (cp >> 12))); }
			out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 63)));
			out.push_back(static_cast<char>(0x80 | (cp & 63)));
		}
	}
	bool string(std::string &out) {
		if (!take('"')) { return false; }
		while (pos < s.size()) {
			const unsigned char c = static_cast<unsigned char>(s[pos++]);
			if (c == '"') { return true; }
			if (c < 0x20) { return false; }
			if (c == '\\') {
				if (pos == s.size()) { return false; }
				switch (s[pos++]) {
					case '"': out.push_back('"'); break;
					case '\\': out.push_back('\\'); break;
					case '/': out.push_back('/'); break;
					case 'b': out.push_back('\b'); break;
					case 'f': out.push_back('\f'); break;
					case 'n': out.push_back('\n'); break;
					case 'r': out.push_back('\r'); break;
					case 't': out.push_back('\t'); break;
					case 'u': {
						unsigned cp;
						if (!hex4(cp)) { return false; }
						if (cp >= 0xd800 && cp <= 0xdbff) {
							unsigned low;
							if (!take('\\') || !take('u') || !hex4(low) || low < 0xdc00 || low > 0xdfff) { return false; }
							cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00;
						} else if (cp >= 0xdc00 && cp <= 0xdfff) { return false; }
						utf8(out, cp);
						break;
					}
					default: return false;
				}
			} else if (c < 0x80) { out.push_back(static_cast<char>(c)); }
			else {
				// Reject overlong UTF-8, surrogate code points and out-of-range values.
				unsigned cp = c & (c < 0xe0 ? 31 : c < 0xf0 ? 15 : 7);
				const int count = c >= 0xc2 && c <= 0xdf ? 1 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : 0;
				if (!count) { return false; }
				for (int i = 0; i < count; ++i) {
					if (pos == s.size()) { return false; }
					const unsigned char next = static_cast<unsigned char>(s[pos++]);
					if ((next & 0xc0) != 0x80) { return false; }
					cp = (cp << 6) | (next & 63);
				}
				if ((count == 1 && cp < 0x80) || (count == 2 && cp < 0x800) || (count == 3 && cp < 0x10000) ||
						(cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) { return false; }
				utf8(out, cp);
			}
		}
		return false;
	}
	bool digits() {
		const size_t start = pos;
		while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') { ++pos; }
		return pos != start;
	}
	bool value(Value &v, unsigned depth) {
		if (depth > 128) { return false; }
		whitespace();
		v.begin = pos;
		if (pos == s.size()) { return false; }
		const char c = s[pos];
		if (c == '"') {
			v.type = Type::string;
			if (!string(v.text)) { return false; }
		} else if (c == '{' || c == '[') {
			v.type = c == '{' ? Type::object : Type::array;
			++pos;
			whitespace();
			const char end = c == '{' ? '}' : ']';
			if (!take(end)) {
				std::set<std::string> seen;
				for (;;) {
					std::string key;
					if (c == '{') {
						if (!string(key)) { return false; }
						if (!seen.insert(key).second) { duplicate_fields = true; }
						whitespace();
						if (!take(':')) { return false; }
					}
					Value child;
					if (!value(child, depth + 1)) { return false; }
					if (depth == 0 && c == '{') { fields[key] = child; }
					whitespace();
					if (take(end)) { break; }
					if (!take(',')) { return false; }
					whitespace();
				}
			}
		} else if (c == '-' || (c >= '0' && c <= '9')) {
			v.type = Type::number;
			take('-');
			if (!take('0') && !digits()) { return false; }
			if (take('.') && !digits()) { return false; }
			if (take('e') || take('E')) {
				if (!take('+')) { take('-'); }
				if (!digits()) { return false; }
			}
			v.text = s.substr(v.begin, pos - v.begin);
		} else {
			const char *literal = c == 't' ? "true" : c == 'f' ? "false" : "null";
			v.type = c == 't' || c == 'f' ? Type::boolean : Type::null_value;
			v.boolean = c == 't';
			const size_t len = std::char_traits<char>::length(literal);
			if (s.compare(pos, len, literal) != 0) { return false; }
			pos += len;
		}
		v.end = pos;
		return true;
	}

public:
	explicit Parser(const std::string &line) : s(line) {}
	const std::map<std::string, Value> &get_fields() const { return fields; }
	// A JSON-RPC id as the relay tracks it: a string, a finite number or null.
	static bool to_id(const Value &v, Id &key) {
		key.type = v.type;
		if (v.type == Type::string) { key.text = v.text; }
		else if (v.type == Type::number) {
			const auto r = std::from_chars(v.text.data(), v.text.data() + v.text.size(), key.number);
			if (r.ec == std::errc::result_out_of_range) {
				// The launcher retains the C locale. Match the server's floating-point
				// underflow to zero, which from_chars reports as out of range.
				key.number = std::strtod(v.text.c_str(), nullptr);
			} else if (r.ec != std::errc() || r.ptr != v.text.data() + v.text.size()) { return false; }
			if (!std::isfinite(key.number)) { return false; }
		} else if (v.type != Type::null_value) { return false; }
		return true;
	}
	// The whole text as one array of strings, for a field's byte span.
	bool string_array(std::vector<std::string> &out) {
		whitespace();
		if (!take('[')) { return false; }
		whitespace();
		if (!take(']')) {
			for (;;) {
				whitespace();
				std::string item;
				if (!string(item)) { return false; }
				out.push_back(std::move(item));
				whitespace();
				if (take(']')) { break; }
				if (!take(',')) { return false; }
			}
		}
		whitespace();
		return pos == s.size();
	}
	Message parse() {
		Message m;
		Value root;
		if (!value(root, 0)) { return m; }
		whitespace();
		if (pos != s.size()) { return m; }
		m.well_formed = true;
		m.root = root.type;
		if (root.type != Type::object) { return m; }
		m.valid = true;
		m.duplicate_fields = duplicate_fields;
		m.bridge_control = fields.count("rah_bridge_query") || fields.count("rah_bridge_reply");
		m.private_control = fields.count("rah_call_deadline") || fields.count("rah_replay_request") ||
				fields.count("rah_replay_reply") || fields.count("rah_replay_cancel") || fields.count("rah_secret");
		for (const auto &field : fields) { m.reserved = m.reserved || field.first.compare(0, 4, "rah_") == 0; }
		const auto query = fields.find("rah_bridge_query");
		if (query != fields.end() && !duplicate_fields && fields.size() == 1 && query->second.type == Type::number) {
			const std::string &n = query->second.text;
			unsigned long long id = 0;
			const auto r = std::from_chars(n.data(), n.data() + n.size(), id);
			if (r.ec == std::errc() && r.ptr == n.data() + n.size() && id > 0 && id <= 9007199254740991ULL) { m.bridge_query = id; }
		}
		const auto handshake = fields.find("rah_ok");
		m.handshake_ok = handshake != fields.end() && handshake->second.type == Type::boolean && handshake->second.boolean;
		const auto id = fields.find("id");
		if (id != fields.end()) {
			const Value &v = id->second;
			Id key;
			if (!to_id(v, key)) { return m; }
			m.id = key;
			m.id_begin = v.begin;
			m.id_end = v.end;
		}
		const auto rpc = fields.find("jsonrpc");
		if (rpc == fields.end() || rpc->second.type != Type::string || rpc->second.text != "2.0") { return m; }
		const auto method = fields.find("method");
		const bool result = fields.count("result") != 0;
		const bool error = fields.count("error") != 0;
		if (method != fields.end()) {
			if (method->second.type == Type::string && !result && !error) {
				m.method = method->second.text;
				m.kind = m.id ? Kind::request : Kind::notification;
			}
		} else if (m.id && result != error && (!error || fields["error"].type == Type::object)) {
			m.kind = Kind::response;
			m.success = result;
		}
		return m;
	}
};

inline Message parse(const std::string &line) { return Parser(line).parse(); }

} // namespace rah_json
