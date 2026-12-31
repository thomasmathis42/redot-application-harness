/**************************************************************************/
/*  rah_transaction_store.cpp                                             */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_transaction_store.h"

#include "rah_invariant_checker.h"
#include "rah_read_support.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/compression.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/file_access_memory.h"
#include "core/io/json.h"
#include "core/io/resource_format_binary.h"
#include "core/object/class_db.h"
#include "core/os/time.h"
#include "core/os/os.h"
#include "core/variant/variant_parser.h"

#include "modules/modules_enabled.gen.h"
#ifdef MODULE_GDSCRIPT_ENABLED
#include "modules/gdscript/gdscript_parser.h"
#endif

namespace {
// Inspect only the external resource table. The proposed bytes may have no
// file on disk, and relative references belong to the original resource.
void saved_native_dependencies(const String &p_path, const Vector<uint8_t> &p_bytes, List<String> &r_dependencies) {
	if (p_bytes.size() < 4) {
		return;
	}
	const String ext = p_path.get_extension().to_lower();
	if (ext == "tscn" || ext == "tres") {
		VariantParser::StreamString stream;
		stream.s = String::utf8((const char *)p_bytes.ptr(), p_bytes.size());
		VariantParser::Tag tag;
		String error;
		int line = 1;
		if (VariantParser::parse_tag(&stream, line, error, tag) != OK || (tag.name != "gd_scene" && tag.name != "gd_resource")) {
			return;
		}
		while (VariantParser::parse_tag(&stream, line, error, tag) == OK && tag.name == "ext_resource") {
			if (!tag.fields.has("path") || tag.fields["path"].get_type() != Variant::STRING) {
				continue;
			}
			String path = tag.fields["path"];
			if (tag.fields.has("uid") && String(tag.fields["uid"]).begins_with("uid://")) {
				path = String(tag.fields["uid"]) + "::::" + path;
			}
			r_dependencies.push_back(path);
		}
	} else if (!memcmp(p_bytes.ptr(), "RSRC", 4) || !memcmp(p_bytes.ptr(), "RSCC", 4)) {
		Ref<FileAccessMemory> file;
		file.instantiate();
		file->open_custom(p_bytes.ptr(), p_bytes.size());
		ResourceLoaderBinary loader;
		loader.get_dependencies(file, &r_dependencies, false);
	}
}

// ResourceFormatLoaderBinary::get_resource_uid requires a named file.
// Read just the pinned binary header from the content store instead.
ResourceUID::ID binary_uid(const Vector<uint8_t> &p_bytes) {
	if (p_bytes.size() < 20) {
		return ResourceUID::INVALID_ID;
	}
	Ref<FileAccessMemory> file;
	file.instantiate();
	file->open_custom(p_bytes.ptr(), p_bytes.size());
	file->seek(4);
	// The pinned saver writes 4 KiB blocks. Decode only the first one,
	// without allocating a block table from an unrelated file's header.
	uint8_t header[4096];
	if (!memcmp(p_bytes.ptr(), "RSCC", 4)) {
		const uint32_t mode = file->get_32();
		const uint32_t block = file->get_32();
		const uint32_t total = file->get_32();
		const uint32_t size = file->get_32();
		if (mode > Compression::MODE_BROTLI || block != sizeof(header) || total < 44 || size == 0) {
			return ResourceUID::INVALID_ID;
		}
		const uint64_t offset = 16 + 4 * (total / block + 1);
		const uint32_t length = MIN(total, block);
		if (offset + size > file->get_length() || Compression::decompress(header, length, p_bytes.ptr() + offset, size, Compression::Mode(mode)) != length) {
			return ResourceUID::INVALID_ID;
		}
		file->open_custom(header, length);
	} else if (memcmp(p_bytes.ptr(), "RSRC", 4)) {
		return ResourceUID::INVALID_ID;
	}
	// Endianness, real size, three version fields, length-prefixed type,
	// metadata offset, flags and UID.
	if (file->get_length() - file->get_position() < 44) {
		return ResourceUID::INVALID_ID;
	}
	file->set_big_endian(file->get_32() != 0);
	file->seek(file->get_position() + 16);
	const uint32_t length = file->get_32();
	if (length > file->get_length() - file->get_position() - 20) {
		return ResourceUID::INVALID_ID;
	}
	file->seek(file->get_position() + length + 8);
	return (file->get_32() & ResourceFormatSaverBinaryInstance::FORMAT_FLAG_UIDS) ? ResourceUID::ID(file->get_64()) : ResourceUID::INVALID_ID;
}

ResourceUID::ID saved_uid(const String &p_path, const Vector<uint8_t> &p_bytes) {
	const String ext = p_path.get_extension().to_lower();
	if (p_bytes.is_empty()) {
		return ResourceUID::INVALID_ID;
	}
	if (ext != "tscn" && ext != "tres" && ext != "import" && ext != "uid") {
		return binary_uid(p_bytes);
	}
	VariantParser::StreamString stream;
	stream.s = String::utf8((const char *)p_bytes.ptr(), p_bytes.size());
	ResourceUID *uids = ResourceUID::get_singleton();
	if (ext == "uid") {
		return uids->text_to_id(stream.s.get_slice("\n", 0).strip_edges());
	}
	VariantParser::Tag tag;
	String error;
	int line = 1;
	if (VariantParser::parse_tag(&stream, line, error, tag) != OK) {
		return ResourceUID::INVALID_ID;
	}
	if ((tag.name == "gd_scene" || tag.name == "gd_resource") && tag.fields.has("uid")) {
		return uids->text_to_id(tag.fields["uid"]);
	}
	if (tag.name == "remap" && ext == "import") {
		while (true) {
			String key;
			Variant value;
			if (VariantParser::parse_tag_assign_eof(&stream, line, error, tag, key, value, nullptr, true) != OK || key.is_empty()) {
				break;
			}
			if (key == "uid") {
				return uids->text_to_id(value);
			}
		}
	}
	return ResourceUID::INVALID_ID;
}

String bytes_hash(const Vector<uint8_t> &p_bytes) {
	unsigned char hash[32];
	CryptoCore::sha256(p_bytes.ptr(), p_bytes.size(), hash);
	return String::hex_encode_buffer(hash, 32);
}

Error checked_blob(const RAHTransactionStore &p_store, const String &p_hash, Vector<uint8_t> &r_bytes) {
	if (p_hash.length() != 64 || !p_hash.is_valid_hex_number(false)) {
		return ERR_FILE_CORRUPT;
	}
	r_bytes = p_store.blob(p_hash);
	return bytes_hash(r_bytes) == p_hash ? OK : ERR_FILE_CORRUPT;
}

// A class or trait can supply both a type and an inheritance target.
// A struct supplies only a type. Keep both lookups independent of live registrations.
StringName saved_type_key(const StringName &p_name) {
	return "type:" + String(p_name);
}

Array saved_script_names(const String &p_path, const Vector<uint8_t> &p_bytes) {
	Array names;
#ifdef MODULE_GDSCRIPT_ENABLED
	if (p_bytes.is_empty()) {
		return names;
	}
	// Match the editor's global struct scan. Only parse the body when
	// necessary, without loading or analyzing the saved script.
	const String source = String::utf8((const char *)p_bytes.ptr(), p_bytes.size());
	GDScriptParser parser;
	parser.parse(source, p_path, false, source.contains("struct_name"));
	const GDScriptParser::ClassNode *head = parser.get_tree();
	if (!head) {
		return names;
	}
	if (head->identifier) {
		names.push_back(head->identifier->name);
		names.push_back(saved_type_key(head->identifier->name));
	}
	for (const GDScriptParser::ClassNode::Member &member : head->members) {
		if (member.type == GDScriptParser::ClassNode::Member::STRUCT && member.m_struct->is_global && member.m_struct->identifier) {
			names.push_back(saved_type_key(member.m_struct->identifier->name));
		}
	}
#endif
	return names;
}

// Keep expressions separate from annotations and inheritance targets.
// Only expressions can be shadowed by an inherited value.
struct SavedExpressions {
	struct Scope {
		Variant script;
		Variant preload;
		Vector<StringName> nested;
		bool trait = false;
		bool enclosing = false;
	};
	HashMap<StringName, bool> class_only;
	Vector<Scope> pending;
	StringName native;

	bool is_native_member(const StringName &p_name) const {
		return native != StringName() &&
				(ClassDB::has_property(native, p_name) || ClassDB::has_method(native, p_name) || ClassDB::has_signal(native, p_name) ||
						ClassDB::has_integer_constant(native, p_name) || ClassDB::has_enum(native, p_name));
	}
};

#ifdef MODULE_GDSCRIPT_ENABLED
Variant saved_preload(const GDScriptParser::ConstantNode *p_constant, const String &p_path) {
	const auto *init = p_constant->initializer;
	if (p_constant->datatype_specifier || !init || init->type != GDScriptParser::Node::PRELOAD) {
		return Variant();
	}
	const auto *path = static_cast<const GDScriptParser::PreloadNode *>(init)->path;
	if (!path || path->type != GDScriptParser::Node::LITERAL) {
		return Variant();
	}
	const Variant &value = static_cast<const GDScriptParser::LiteralNode *>(path)->value;
	if (value.get_type() != Variant::STRING && value.get_type() != Variant::STRING_NAME) {
		return Variant();
	}
	return RAHReadSupport::dependency_resource_path(value, p_path);
}

enum class AncestorSource { CLASS, TRAIT, OUTER };

// Copy the names while their parser is alive. A trait contributes its
// members and other traits it uses, but its base only constrains the user.
void saved_ancestors(const GDScriptParser::ClassNode *p_class, const String &p_path, SavedExpressions &r_refs, AncestorSource p_source, bool p_enclosing) {
	auto queue = [&](const String &p_file, const Vector<GDScriptParser::IdentifierNode *> &p_chain, bool p_trait) {
		SavedExpressions::Scope scope;
		scope.trait = p_trait;
		scope.enclosing = p_enclosing;
		int first = 0;
		if (!p_file.is_empty()) {
			scope.script = RAHReadSupport::dependency_resource_path(p_file, p_path);
		} else if (p_chain.is_empty()) {
			scope.script = SNAME("RefCounted");
		} else {
			const StringName name = p_chain[0]->name;
			scope.script = name;
			first = 1;
			for (const auto *owner = p_class; owner; owner = owner->outer) {
				using Member = GDScriptParser::ClassNode::Member;
				if (!owner->has_member(name)) {
					// A script base is searched before the next outer class.
					// Avoid guessing which alias it supplies.
					if ((p_trait || owner != p_class) && (!owner->extends_path.is_empty() ||
								(!owner->extends.is_empty() && !ClassDB::class_exists(owner->extends[0]->name)))) {
						break;
					}
					continue;
				}
				const auto member = owner->get_member(name);
				if (member.type == Member::CONSTANT) {
					// Resolve a literal preload only if no registered base wins.
					scope.preload = saved_preload(member.constant, p_path);
					break;
				}
				if (member.type == (p_trait ? Member::TRAIT : Member::CLASS)) {
					scope.script = p_path;
					first = 0;
					for (const auto *parent = owner; parent->outer; parent = parent->outer) {
						scope.nested.push_back(parent->identifier->name);
					}
					scope.nested.reverse();
					break;
				}
			}
		}
		for (int i = first; i < p_chain.size(); i++) {
			scope.nested.push_back(p_chain[i]->name);
		}
		r_refs.pending.push_back(scope);
	};
	if (p_source != AncestorSource::TRAIT) {
		queue(p_class->extends_path, p_class->extends, false);
	}
	// An enclosing class may have resolved inheritance
	// without merging its traits. Keep possible global references.
	if (p_source == AncestorSource::OUTER) {
		return;
	}
	for (const auto *used : p_class->traits) {
		// With a qualified name the pinned analyzer ignores the file prefix.
		queue(used->name.is_empty() ? used->path : String(), used->name, true);
	}
}

bool visible_from_inner_class(GDScriptParser::ClassNode::Member::Type p_kind) {
	using Member = GDScriptParser::ClassNode::Member;
	return p_kind == Member::CLASS || p_kind == Member::TRAIT || p_kind == Member::ENUM || p_kind == Member::STRUCT || p_kind == Member::CONSTANT;
}

// The parser uses identifiers for declarations and labels too. Collect
// only direct value operands. The flat node walk visits nested expressions.
void saved_value_operands(const GDScriptParser::Node *p_node, HashSet<const GDScriptParser::Node *> &r_values) {
	using P = GDScriptParser;
	using Node = P::Node;
	auto add = [&](const Node *p_value) {
		if (p_value && p_value->type == Node::IDENTIFIER) {
			r_values.insert(p_value);
		}
	};
	switch (p_node->type) {
		case Node::VARIABLE:
		case Node::PARAMETER:
			add(static_cast<const P::AssignableNode *>(p_node)->initializer);
			break;
		case Node::ASSIGNMENT:
			add(static_cast<const P::AssignmentNode *>(p_node)->assigned_value);
			break;
		case Node::RETURN:
			add(static_cast<const P::ReturnNode *>(p_node)->return_value);
			break;
		case Node::TYPE_TEST:
			add(static_cast<const P::TypeTestNode *>(p_node)->operand);
			break;
		case Node::IF:
			add(static_cast<const P::IfNode *>(p_node)->condition);
			break;
		case Node::WHILE:
			add(static_cast<const P::WhileNode *>(p_node)->condition);
			break;
		case Node::ASSERT:
			add(static_cast<const P::AssertNode *>(p_node)->condition);
			break;
		case Node::FOR:
			add(static_cast<const P::ForNode *>(p_node)->list);
			break;
		case Node::AWAIT:
			add(static_cast<const P::AwaitNode *>(p_node)->to_await);
			break;
		case Node::SUITE:
			// The parser stores a match guard as a single expression in a suite.
			for (const Node *statement : static_cast<const P::SuiteNode *>(p_node)->statements) {
				add(statement);
			}
			break;
		case Node::MATCH:
			add(static_cast<const P::MatchNode *>(p_node)->test);
			break;
		case Node::PATTERN: {
			const auto *pattern = static_cast<const P::PatternNode *>(p_node);
			if (pattern->pattern_type == P::PatternNode::PT_EXPRESSION) {
				add(pattern->expression);
			}
		} break;
		case Node::CALL:
			for (const Node *arg : static_cast<const P::CallNode *>(p_node)->arguments) {
				add(arg);
			}
			break;
		case Node::ARRAY:
			for (const Node *item : static_cast<const P::ArrayNode *>(p_node)->elements) {
				add(item);
			}
			break;
		case Node::DICTIONARY: {
			const auto *dict = static_cast<const P::DictionaryNode *>(p_node);
			for (const auto &item : dict->elements) {
				if (dict->style == P::DictionaryNode::PYTHON_DICT) {
					add(item.key);
				}
				add(item.value);
			}
		} break;
		case Node::TERNARY_OPERATOR: {
			const auto *choice = static_cast<const P::TernaryOpNode *>(p_node);
			add(choice->condition);
			add(choice->true_expr);
			add(choice->false_expr);
		} break;
		case Node::CAST:
			add(static_cast<const P::CastNode *>(p_node)->operand);
			break;
		case Node::SUBSCRIPT: {
			const auto *access = static_cast<const P::SubscriptNode *>(p_node);
			if (!access->is_attribute) {
				add(access->index);
				// Script members accept string keys. A numeric index into a
				// collection does not make the collection a class.
				if (access->index && access->index->type == Node::LITERAL) {
					const Variant::Type key = static_cast<const P::LiteralNode *>(access->index)->value.get_type();
					if (key != Variant::STRING && key != Variant::STRING_NAME) {
						break;
					}
				}
				add(access->base);
			}
		} break;
		case Node::UNARY_OPERATOR: {
			const auto *op = static_cast<const P::UnaryOpNode *>(p_node);
			if (op->operation == P::UnaryOpNode::OP_LOGIC_NOT) {
				add(op->operand);
			}
		} break;
		case Node::BINARY_OPERATOR: {
			const auto *op = static_cast<const P::BinaryOpNode *>(p_node);
			if (op->operation == P::BinaryOpNode::OP_MODULO) {
				add(op->right_operand); // String formatting.
			} else if (op->operation == P::BinaryOpNode::OP_COMP_EQUAL || op->operation == P::BinaryOpNode::OP_COMP_NOT_EQUAL ||
					op->operation == P::BinaryOpNode::OP_CONTENT_TEST || op->operation == P::BinaryOpNode::OP_LOGIC_AND || op->operation == P::BinaryOpNode::OP_LOGIC_OR) {
				add(op->left_operand);
				add(op->right_operand);
			}
		} break;
		default:
			break;
	}
}
#endif

// Parse without analysis: referenced scripts can still be absent. The pinned
// parser links each allocated node to the preceding one. A final untyped
// member in the scratch copy gives us a starting point after every type,
// including casts, local declarations and individual collection arguments.
HashSet<StringName> saved_type_names(const String &p_path, const String &p_source, HashSet<StringName> &r_class_names, Vector<SavedExpressions> &r_expressions) {
	HashSet<StringName> names;
#ifdef MODULE_GDSCRIPT_ENABLED
	String marker = "_rah_end";
	while (p_source.contains(marker)) {
		marker = marker + marker;
	}
	GDScriptParser parser;
	if (parser.parse(p_source + "\nvar " + marker + "\n", p_path, false, true) != OK) {
		return names;
	}
	const GDScriptParser::ClassNode *head = parser.get_tree();
	if (!head || !head->has_member(marker)) {
		return names;
	}
	using Node = GDScriptParser::Node;
	using Class = GDScriptParser::ClassNode;
	HashMap<const Class *, int> groups;
	const Node *last = head->get_member(marker).get_source_node();
	// Expression nodes have no declaring class. The allocation list puts
	// nested classes before their owners, including in member initializers.
	Vector<const Class *> scopes;
	Vector<const GDScriptParser::EnumNode *> enums;
	HashSet<const Node *> constructors;
	HashSet<const Node *> values;
	for (const Node *node = last; node; node = node->next) {
		saved_value_operands(node, values);
		if (node->type == Node::CLASS || node->type == Node::TRAIT) {
			scopes.push_back(static_cast<const Class *>(node));
		} else if (node->type == Node::ENUM) {
			enums.push_back(static_cast<const GDScriptParser::EnumNode *>(node));
		} else if (node->type == Node::CALL) {
			const auto *call = static_cast<const GDScriptParser::CallNode *>(node);
			if (call->function_name == SNAME("new") && call->get_callee_type() == Node::SUBSCRIPT) {
				constructors.insert(call->callee);
			}
		}
	}
	for (const Node *node = last; node; node = node->next) {
		bool class_only = false;
		const GDScriptParser::IdentifierNode *root = nullptr;
		if (node->type == Node::TYPE) {
			const auto &chain = static_cast<const GDScriptParser::TypeNode *>(node)->type_chain;
			if (chain.is_empty()) {
				continue; // void
			}
			root = chain[0];
			class_only = chain.size() > 1;
			if (root->suite && root->suite->has_local(root->name)) {
				continue;
			}
		} else if (node->type == Node::IDENTIFIER && values.has(node)) {
			root = static_cast<const GDScriptParser::IdentifierNode *>(node);
			class_only = true;
		} else if (node->type == Node::SUBSCRIPT) {
			// Each dot gets its own node. In Part.Inner.create() only
			// Part.Inner has a bare receiver, so only Part is looked up.
			const auto *access = static_cast<const GDScriptParser::SubscriptNode *>(node);
			if (!access->is_attribute || !access->base || access->base->type != Node::IDENTIFIER) {
				continue;
			}
			root = static_cast<const GDScriptParser::IdentifierNode *>(access->base);
			// A struct can be constructed, but cannot supply a callable
			// reference such as "var factory = Part.new".
			class_only = !constructors.has(node);
		}
		if (!root || (head->identifier && head->identifier->name == root->name) ||
				root->name == SNAME("Variant") || GDScriptParser::get_builtin_type(root->name) < Variant::VARIANT_MAX) {
			continue;
		}
		const Class *owner = head;
		bool shadowed = false;
		const bool expression = node->type != Node::TYPE;
		if (expression) {
			// A local's initializer can still see a global of the same name.
			if (root->source != GDScriptParser::IdentifierNode::UNDEFINED_SOURCE) {
				continue;
			}
			// Named enum values are local to their enum, outside the class member table.
			for (const auto *scope : enums) {
				if (!scope->identifier || root->start_line < scope->start_line || root->start_line > scope->end_line ||
						(root->start_line == scope->start_line && root->start_column < scope->start_column) ||
						(root->start_line == scope->end_line && root->start_column > scope->end_column)) {
					continue;
				}
				for (const auto &value : scope->values) {
					if (value.identifier->name == root->name) {
						shadowed = true;
						break;
					}
				}
				break;
			}
			for (const Class *scope : scopes) {
				if (scope->start_line <= root->start_line && root->start_line <= scope->end_line) {
					owner = scope;
					break;
				}
			}
		}
		for (const Class *scope = owner; scope; scope = scope->outer) {
			if (!scope->has_member(root->name)) {
				continue;
			}
			using Member = Class::Member;
			const Member::Type kind = scope->get_member(root->name).type;
			if ((expression && (scope == owner || kind == Member::ENUM_VALUE)) || visible_from_inner_class(kind)) {
				shadowed = true;
				break;
			}
		}
		if (shadowed) {
			continue;
		}
		if (expression) {
			// Siblings may resolve the same name differently. Keep only
			// copied names and paths when the scratch parser goes away.
			if (!groups.has(owner)) {
				groups.insert(owner, r_expressions.size());
				r_expressions.push_back(SavedExpressions());
				auto &group = r_expressions.write[groups[owner]];
				for (const Class *scope = owner; scope; scope = scope->outer) {
					const bool outer = scope != owner;
					saved_ancestors(scope, p_path, group, outer ? AncestorSource::OUTER : AncestorSource::CLASS, outer);
				}
			}
			auto &refs = r_expressions.write[groups[owner]].class_only;
			if (class_only || !refs.has(root->name)) {
				refs.insert(root->name, class_only);
			}
			continue;
		}
		// A global struct supplies a type and a constructor, but cannot
		// replace a class or trait used for a nested type or static member.
		(class_only ? r_class_names : names).insert(root->name);
	}
#endif
	return names;
}

// The transaction manifest also holds backups and nested projects that
// EditorFileSystem skips when registering global script names.
bool script_in_project(const String &p_path, const Dictionary &p_versions) {
	for (String dir = p_path.get_base_dir(); dir != "res://" && !dir.is_empty(); dir = dir.get_base_dir()) {
		if (dir.get_file().begins_with(".") || p_versions.has(dir.path_join(".gdignore")) || p_versions.has(dir.path_join("project.godot"))) {
			return false;
		}
	}
	return true;
}

// An external deletion can leave the sidecar in place, so test its owner.
// A surviving rename keeps its live UID and must not pull the old path back.
Error index_saved_paths(const RAHTransactionStore &p_store, const Dictionary &p_versions, const Dictionary &p_current, RAHTransactionStore::RestoreLookup &r_lookup, bool p_names) {
	bool &indexed = p_names ? r_lookup.indexed_names : r_lookup.indexed_uids;
	if (indexed) {
		return OK;
	}
	for (const String &path : p_versions.keys()) {
		const bool sidecar = path.ends_with(".uid") || path.ends_with(".import");
		const String owner = sidecar ? path.get_basename() : path;
		if (p_names) {
			if (path.get_extension().to_lower() != "gd" || !script_in_project(path, p_versions)) {
				continue;
			}
		} else if (p_current.has(owner) || !p_versions.has(owner) || (!sidecar && !RAHInvariantChecker::is_resource_file(path, true))) {
			continue;
		}
		// Read declarations from the proposed versions, even if the live
		// registry still points at a deleted or replaced script.
		const String latest = p_versions[path];
		const String earlier = r_lookup.earlier.get(path, latest);
		for (const String &hash : { latest, earlier }) {
			const String key = hash + "." + path.get_extension().to_lower();
			if (!r_lookup.parsed.has(key)) {
				Vector<uint8_t> bytes;
				if (checked_blob(p_store, hash, bytes) != OK) {
					return ERR_FILE_CORRUPT;
				}
				if (p_names) {
					r_lookup.parsed[key] = saved_script_names(path, bytes);
				} else {
					const ResourceUID::ID uid = saved_uid(path, bytes);
					r_lookup.parsed[key] = uid == ResourceUID::INVALID_ID ? Variant() : Variant(uid);
				}
			}
			const Variant &ids = r_lookup.parsed[key];
			// A rename can leave the same ID in another file's latest deletion.
			// Keep ambiguity local to each set of candidates.
			Dictionary &paths = p_current.has(owner) ? r_lookup.surviving_names : (hash == latest ? r_lookup.paths : r_lookup.earlier_paths);
			auto add_id = [&](const Variant &id) {
				paths[id] = paths.get(id, owner) == Variant(owner) ? Variant(owner) : Variant();
			};
			if (p_names) {
				for (const Variant &name : Array(ids)) {
					add_id(name);
				}
			} else if (ids.get_type() != Variant::NIL) {
				add_id(ids);
			}
			if (earlier == latest) {
				break;
			}
		}
	}
	indexed = true;
	return OK;
}

// Follow the proposed base scripts and traits, never the live registry.
// Different classes in the same file may supply different names.
Error filter_inherited(const RAHTransactionStore &p_store, const Dictionary &p_versions, const Dictionary &p_current, RAHTransactionStore::RestoreLookup &p_lookup, SavedExpressions &r_refs) {
#ifdef MODULE_GDSCRIPT_ENABLED
	using Member = GDScriptParser::ClassNode::Member;
	HashSet<String> seen;
	while (!r_refs.class_only.is_empty() && !r_refs.pending.is_empty()) {
		const auto scope = r_refs.pending[r_refs.pending.size() - 1];
		r_refs.pending.remove_at(r_refs.pending.size() - 1);
		Variant base = scope.script;
		if (base.get_type() == Variant::STRING_NAME) {
			const StringName name = base;
			if (ClassDB::class_exists(name) && ClassDB::is_class_exposed(name)) {
				if (!scope.trait && !scope.enclosing && scope.nested.is_empty()) {
					r_refs.native = name;
				}
				continue;
			}
			if (index_saved_paths(p_store, p_versions, p_current, p_lookup, true) != OK) {
				return ERR_FILE_CORRUPT;
			}
			base = p_lookup.resolve(name);
			if (base.get_type() == Variant::NIL && !p_lookup.surviving_names.has(name) && !p_lookup.paths.has(name) &&
					!p_lookup.earlier_paths.has(name) && !ProjectSettings::get_singleton()->has_autoload(name)) {
				base = scope.preload;
			}
		}
		if (base.get_type() != Variant::STRING || !p_versions.has(base)) {
			continue;
		}
		const String path = base;
		// A base reached again through direct inheritance exposes more
		// members than when reached through an enclosing class.
		String key = scope.enclosing ? "outer:" + path : path;
		for (const StringName &name : scope.nested) {
			key += "::" + String(name);
		}
		if (path.get_extension().to_lower() != "gd" || seen.has(key)) {
			continue;
		}
		const String version = p_lookup.required_earlier.has(path) ? p_lookup.earlier.get(path, p_versions[path]) : p_versions[path];
		Vector<uint8_t> bytes;
		if (checked_blob(p_store, version, bytes) != OK) {
			return ERR_FILE_CORRUPT;
		}
		GDScriptParser parser;
		if (bytes.is_empty() || parser.parse(String::utf8((const char *)bytes.ptr(), bytes.size()), path, false, true) != OK) {
			continue;
		}
		const auto *head = parser.get_tree();
		for (const StringName &name : scope.nested) {
			const auto *member = head->has_member(name) ? &head->members[head->members_indices[name]] : nullptr;
			if (!member || (member->type != Member::CLASS && member->type != Member::TRAIT)) {
				head = nullptr;
				break;
			}
			head = member->m_class;
		}
		if (!head || scope.trait != (head->type == GDScriptParser::Node::TRAIT)) {
			continue;
		}
		seen.insert(key);
		for (const auto &member : head->members_indices) {
			const auto kind = head->members[member.value].type;
			if ((!scope.trait || kind != Member::TRAIT) && (!scope.enclosing || visible_from_inner_class(kind) || kind == Member::ENUM_VALUE)) {
				r_refs.class_only.erase(member.key);
			}
		}
		if (!scope.trait) {
			for (const auto *outer = head->outer; outer; outer = outer->outer) {
				saved_ancestors(outer, path, r_refs, AncestorSource::OUTER, true);
				for (const auto &member : outer->members_indices) {
					const auto kind = outer->members[member.value].type;
					if (visible_from_inner_class(kind) || kind == Member::ENUM_VALUE) {
						r_refs.class_only.erase(member.key);
					}
				}
			}
		}
		saved_ancestors(head, path, r_refs, scope.trait ? AncestorSource::TRAIT : AncestorSource::CLASS, scope.enclosing);
	}
#endif
	return OK;
}

Vector<uint8_t> json_bytes(const Variant &p_value) {
	const CharString json = JSON::stringify(p_value, "", true).utf8();
	Vector<uint8_t> bytes;
	bytes.resize(json.length());
	memcpy(bytes.ptrw(), json.get_data(), json.length());
	return bytes;
}

Variant redact(const Variant &p_value) {
	if (p_value.get_type() == Variant::STRING || p_value.get_type() == Variant::STRING_NAME) {
		return RAHReadSupport::safe_text(p_value);
	}
	if (p_value.get_type() == Variant::DICTIONARY) {
		Dictionary out;
		const Dictionary input = p_value;
		for (const Variant &key : input.keys()) {
			out[RAHReadSupport::safe_text(key)] = redact(input[key]);
		}
		return out;
	}
	if (p_value.get_type() == Variant::ARRAY) {
		Array out;
		for (const Variant &item : Array(p_value)) {
			out.push_back(redact(item));
		}
		return out;
	}
	return p_value;
}
} // namespace

Error RAHTransactionStore::_write_bytes(const String &p_path, const Vector<uint8_t> &p_bytes) {
	Error error;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE, &error);
	if (file.is_null()) {
		return error;
	}
	// The platform's safe-save rename happens on close, after get_error().
	const String temporary = file->get_path_absolute();
	const bool stored = file->store_buffer(p_bytes);
	file->flush();
	error = file->get_error();
	file->close();
	const String destination = ProjectSettings::get_singleton()->globalize_path(p_path).simplify_path().replace("\\", "/");
	if (temporary != destination && temporary.ends_with(".tmp") && FileAccess::exists(temporary)) {
		DirAccess::remove_absolute(temporary);
	}
	if (!stored || error != OK || FileAccess::get_sha256(p_path) != bytes_hash(p_bytes)) {
		return ERR_FILE_CANT_WRITE;
	}
	return OK;
}

Error RAHTransactionStore::open(const String &p_directory) {
	if (_store_path(p_directory) != OK) {
		return ERR_FILE_BAD_PATH;
	}
	const String workspace = ProjectSettings::get_singleton()->globalize_path("res://").simplify_path().replace("\\", "/").to_lower().trim_suffix("/");
	const String target = ProjectSettings::get_singleton()->globalize_path(p_directory).simplify_path().replace("\\", "/").to_lower().trim_suffix("/");
	if (target == workspace || target.begins_with(workspace + "/")) {
		return ERR_FILE_BAD_PATH;
	}
	Error error = DirAccess::make_dir_recursive_absolute(p_directory.path_join("blobs"));
	if (error != OK) {
		return error;
	}
	directory = p_directory;
	log_needs_repair = false;
	manifest.clear();
	log.clear();
	stamps.clear();
	last_scan_time = 0;
	const String pending_path = directory.path_join("pending.json");
	Dictionary pending;
	if (FileAccess::exists(pending_path)) {
		const Variant value = JSON::parse_string(FileAccess::get_file_as_string(pending_path));
		if (value.get_type() != Variant::DICTIONARY || Dictionary(value).get("before", Variant()).get_type() != Variant::DICTIONARY) {
			return ERR_FILE_CORRUPT;
		}
		pending = value;
	}
	initialized = FileAccess::exists(directory.path_join("manifest.json"));
	int64_t accepted_id = -1;
	if (initialized) {
		Variant value = JSON::parse_string(FileAccess::get_file_as_string(directory.path_join("manifest.json")));
		if (value.get_type() != Variant::DICTIONARY) {
			return ERR_FILE_CORRUPT;
		}
		const Dictionary record = value;
		if (record.has("last_transaction_id")) {
			if (record.get("files", Variant()).get_type() != Variant::DICTIONARY) {
				return ERR_FILE_CORRUPT;
			}
			accepted_id = record["last_transaction_id"];
			manifest = record["files"];
		} else {
			// Read the original flat manifest; the next completion upgrades it.
			manifest = record;
		}
	} else if (!pending.is_empty()) {
		// Some platforms remove the old manifest before renaming the new one.
		// The pending baseline retains unchanged files across that crash window.
		manifest = Dictionary(pending["before"]).duplicate();
		accepted_id = pending.get("log_size", 0);
		initialized = true;
	}
	const String log_path = directory.path_join("log.jsonl");
	Vector<uint64_t> log_ends;
	log_ends.push_back(0);
	if (FileAccess::exists(log_path)) {
		const String text = FileAccess::get_file_as_string(log_path);
		const int end = text.rfind("\n");
		const String complete = end < 0 ? String() : text.substr(0, end + 1);
		if (complete.length() != text.length()) {
			WARN_PRINT("RAH: dropped an interrupted final transaction log line.");
			error = _truncate_log(complete.utf8().length());
			if (error != OK) {
				return error;
			}
		}
		for (const String &line : complete.split("\n", false)) {
			const Variant value = JSON::parse_string(line);
			if (value.get_type() != Variant::DICTIONARY || int64_t(Dictionary(value).get("id", 0)) != log.size() + 1) {
				return ERR_FILE_CORRUPT;
			}
			Dictionary entry = value;
			entry["id"] = int64_t(log.size() + 1);
			Array ids;
			const Variant old = entry.get("reverts", Variant());
			if (old.get_type() == Variant::ARRAY) {
				for (const Variant &id : Array(old)) {
					ids.push_back(int64_t(id));
				}
			} else if (old.get_type() != Variant::NIL) {
				ids.push_back(int64_t(old));
			}
			entry["reverts"] = ids;
			log.push_back(entry);
			log_ends.push_back(log_ends[log_ends.size() - 1] + line.utf8().length() + 1);
		}
	}
	if (accepted_id < 0) {
		accepted_id = log.size(); // Legacy manifests were written after their log.
	}
	if (accepted_id > log.size()) {
		return ERR_FILE_CORRUPT;
	}
	if (accepted_id < log.size()) {
		Dictionary replayed = manifest.duplicate();
		for (int i = accepted_id; i < log.size(); i++) {
			for (const Dictionary &change : Array(Dictionary(log[i])["changes"])) {
				if (change["after"].get_type() == Variant::NIL) {
					replayed.erase(change["path"]);
				} else {
					replayed[change["path"]] = change["after"];
				}
			}
		}
		Dictionary disk;
		error = scan(disk, true);
		if (error != OK) {
			return error;
		}
		bool on_disk = true;
		for (int i = accepted_id; i < log.size(); i++) {
			for (const Dictionary &change : Array(Dictionary(log[i])["changes"])) {
				on_disk = on_disk && disk.get(change["path"], Variant()) == replayed.get(change["path"], Variant());
			}
		}
		if (on_disk) {
			WARN_PRINT("RAH: rebuilt the manifest from the trailing transaction log.");
			manifest = replayed;
		} else {
			WARN_PRINT("RAH: dropped unaccepted trailing transactions whose after-state is not on disk.");
			error = _truncate_log(log_ends[accepted_id]);
			if (error != OK) {
				return error;
			}
			log.resize(accepted_id);
		}
		error = _write_manifest(manifest);
		if (error != OK) {
			return error;
		}
	}
	if (!pending.is_empty()) {
		if (int64_t(pending.get("log_size", log.size())) >= log.size()) {
			Dictionary after;
			error = scan(after, true);
			if (error != OK) {
				return error;
			}
			const Array changes = diff(pending["before"], after);
			Dictionary transaction;
			Dictionary args;
			args["interrupted_tool"] = pending.get("tool", "unknown");
			error = changes.is_empty() ? complete(after) : accept("interrupted", args, after, changes, Array(), transaction);
		} else {
			error = complete(manifest);
		}
	}
	return error;
}

Error RAHTransactionStore::_scan(const String &p_directory, Dictionary &r_manifest, bool p_force) {
	Ref<DirAccess> dir = DirAccess::open(p_directory);
	if (dir.is_null() || dir->list_dir_begin() != OK) {
		return ERR_CANT_OPEN;
	}
	PackedStringArray names;
	for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
		if (name != "." && name != ".." && !(p_directory == "res://" && name == ".godot")) {
			names.push_back(name);
		}
	}
	dir->list_dir_end();
	names.sort();
	for (const String &name : names) {
		const String path = p_directory.path_join(name);
		if (dir->is_link(path)) {
			return ERR_FILE_BAD_PATH;
		}
		if (dir->dir_exists(path)) {
			const Error error = _scan(path, r_manifest, p_force);
			if (error != OK) {
				return error;
			}
			continue;
		}
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
		if (file.is_null()) {
			return ERR_CANT_OPEN;
		}
		Stamp stamp;
		stamp.size = file->get_length();
		stamp.mtime = FileAccess::get_modified_time(path);
		const Stamp *cached = stamps.getptr(path);
		if (!p_force && cached && cached->size == stamp.size && cached->mtime == stamp.mtime && stamp.mtime + 2 < last_scan_time) {
			stamp.hash = cached->hash;
		} else {
			stamp.hash = FileAccess::get_sha256(path);
			if (stamp.hash.is_empty()) {
				return ERR_FILE_CANT_READ;
			}
		}
		const String blob_path = directory.path_join("blobs").path_join(stamp.hash);
		if (!FileAccess::exists(blob_path)) {
			const Vector<uint8_t> bytes = file->get_buffer(stamp.size);
			if (bytes.size() != stamp.size || bytes_hash(bytes) != stamp.hash) {
				return ERR_FILE_CANT_READ;
			}
			const Error error = _write_bytes(blob_path, bytes);
			if (error != OK) {
				return error;
			}
		} else if (FileAccess::get_sha256(blob_path) != stamp.hash) {
			return ERR_FILE_CORRUPT;
		}
		stamps[path] = stamp;
		r_manifest[path] = stamp.hash;
	}
	return OK;
}

Error RAHTransactionStore::_write_json(const String &p_path, const Dictionary &p_value) {
	const Vector<uint8_t> bytes = json_bytes(p_value);
	const String temporary = p_path + ".new";
	Error error = _write_bytes(temporary, bytes);
	if (error == OK) {
		error = DirAccess::rename_absolute(temporary, p_path);
	}
	if (FileAccess::exists(temporary)) {
		DirAccess::remove_absolute(temporary);
	}
	if (error == OK && FileAccess::get_sha256(p_path) != bytes_hash(bytes)) {
		error = ERR_FILE_CANT_WRITE;
	}
	return error;
}

Error RAHTransactionStore::_write_manifest(const Dictionary &p_manifest) {
	return _write_json(directory.path_join("manifest.json"), _manifest_record(p_manifest, log.size()));
}

Dictionary RAHTransactionStore::_manifest_record(const Dictionary &p_manifest, int64_t p_id) {
	Dictionary record;
	record["files"] = p_manifest;
	record["last_transaction_id"] = p_id;
	return record;
}

Error RAHTransactionStore::_truncate_log(uint64_t p_size) {
	Ref<FileAccess> file = FileAccess::open(directory.path_join("log.jsonl"), FileAccess::READ_WRITE);
	if (file.is_null()) {
		return ERR_FILE_CANT_WRITE;
	}
	const Error resized = file->resize(p_size);
	file->flush();
	const Error error = file->get_error();
	const bool correct_size = file->get_length() == p_size;
	file->close();
	return resized == OK && error == OK && correct_size ? OK : ERR_FILE_CANT_WRITE;
}

Error RAHTransactionStore::_store_path(const String &p_path) {
	Ref<DirAccess> dir = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);
	String current = ProjectSettings::get_singleton()->globalize_path(p_path).replace("\\", "/");
	// Check before simplify_path: a link followed by '..' must not hide a link.
	while (!current.is_empty()) {
		if (dir->is_link(current)) {
			return ERR_FILE_BAD_PATH;
		}
		const String parent = current.get_base_dir();
		if (parent == current) {
			break;
		}
		current = parent;
	}
	return OK;
}

Error RAHTransactionStore::scan(Dictionary &r_manifest, bool p_force) {
	r_manifest.clear();
	const Error error = _scan("res://", r_manifest, p_force);
	if (error == OK) {
		last_scan_time = uint64_t(Time::get_singleton()->get_unix_time_from_system());
	}
	return error;
}

Error RAHTransactionStore::detect_drift(Dictionary &r_current) {
	Error error = scan(r_current);
	if (error != OK) {
		return error;
	}
	if (!initialized) {
		error = complete(r_current);
	} else {
		const Array drift = diff(manifest, r_current);
		if (!drift.is_empty()) {
			Dictionary transaction;
			error = accept("external", Dictionary(), r_current, drift, Array(), transaction);
		}
	}
	return error;
}

Error RAHTransactionStore::begin(const String &p_tool, Dictionary &r_before) {
	const Error error = detect_drift(r_before);
	if (error != OK) {
		return error;
	}
	Dictionary pending;
	pending["tool"] = p_tool;
	pending["before"] = r_before;
	pending["log_size"] = log.size();
	return _write_json(directory.path_join("pending.json"), pending);
}

Error RAHTransactionStore::complete(const Dictionary &p_manifest) {
	if (log_needs_repair) {
		return ERR_FILE_CANT_WRITE; // Keep pending recovery until open() repairs the log.
	}
	const Error error = _write_manifest(p_manifest);
	if (error != OK) {
		return error;
	}
	manifest = p_manifest.duplicate();
	initialized = true;
	const String pending = directory.path_join("pending.json");
	return FileAccess::exists(pending) ? DirAccess::remove_absolute(pending) : OK;
}

Vector<uint8_t> RAHTransactionStore::blob(const String &p_hash) const {
	return FileAccess::get_file_as_bytes(directory.path_join("blobs").path_join(p_hash));
}

Array RAHTransactionStore::diff(const Dictionary &p_before, const Dictionary &p_after) {
	PackedStringArray paths;
	for (const Variant &path : p_before.keys()) {
		paths.push_back(path);
	}
	for (const Variant &path : p_after.keys()) {
		if (!p_before.has(path)) {
			paths.push_back(path);
		}
	}
	paths.sort();
	Array result;
	for (const String &path : paths) {
		const Variant before = p_before.get(path, Variant());
		const Variant after = p_after.get(path, Variant());
		if (before != after) {
			Dictionary change;
			change["path"] = path;
			change["before"] = before;
			change["after"] = after;
			result.push_back(change);
		}
	}
	return result;
}

Error RAHTransactionStore::_restore_path(const String &p_path, bool p_remove_target_link) {
	// Validate lexical paths separately: the read helper refuses a target link,
	// whereas restoration must unlink it without following it.
	if (!p_path.begins_with("res://") || p_path.contains("\\") || p_path.contains("::") || p_path.trim_prefix("res://").split("/").has("..")) {
		return ERR_FILE_BAD_PATH;
	}
	Ref<DirAccess> dir = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	String current = "res://";
	const PackedStringArray segments = p_path.trim_prefix("res://").split("/", false);
	if (segments.is_empty() || segments[0] == ".godot") {
		return ERR_FILE_BAD_PATH;
	}
	for (int i = 0; i < segments.size(); i++) {
		if (segments[i] == "." || segments[i] == ".." || segments[i].contains(":")) {
			return ERR_FILE_BAD_PATH;
		}
		current = current.path_join(segments[i]);
		if (dir->is_link(current)) {
			if (i + 1 != segments.size() || !p_remove_target_link) {
				return ERR_FILE_BAD_PATH;
			}
			return dir->remove(current);
		}
	}
	return OK;
}

Error RAHTransactionStore::restore(const Array &p_changes, bool p_before) {
	// Refuse parent links and validate every blob before touching workspace bytes.
	for (const Dictionary &change : p_changes) {
		const String path = change["path"];
		const Error path_error = _restore_path(path.get_base_dir().path_join("rah-restore-check"), false);
		if (path_error != OK) {
			return path_error;
		}
		const Variant hash = change[p_before ? "before" : "after"];
		if (hash.get_type() != Variant::NIL) {
			const String blob_path = directory.path_join("blobs").path_join(hash);
			if (String(hash).length() != 64 || FileAccess::get_sha256(blob_path) != String(hash)) {
				return ERR_FILE_CORRUPT;
			}
		}
	}
	for (const Dictionary &change : p_changes) {
		const String path = change["path"];
		const Variant hash = change[p_before ? "before" : "after"];
		Error error = _restore_path(path, true);
		if (error != OK) {
			return error;
		}
		if (hash.get_type() == Variant::NIL) {
			if (FileAccess::exists(path)) {
				error = DirAccess::remove_absolute(path);
			}
		} else {
			error = DirAccess::make_dir_recursive_absolute(path.get_base_dir());
			if (error == OK) {
				error = _write_bytes(path, blob(hash));
			}
		}
		if (error != OK) {
			return error;
		}
		stamps.erase(path);
	}
	return OK;
}

Variant RAHTransactionStore::RestoreLookup::resolve(const Variant &p_id) {
	if (surviving_names.has(p_id)) {
		return surviving_names[p_id];
	}
	if (paths.has(p_id)) {
		return paths[p_id];
	}
	const Variant earlier_path = earlier_paths.get(p_id, Variant());
	if (earlier_path.get_type() == Variant::STRING) {
		required_earlier.insert(earlier_path);
	}
	return earlier_path;
}

Variant RAHTransactionStore::RestoreLookup::resolve_type(const StringName &p_name, int p_written) {
	const StringName key = saved_type_key(p_name);
	const Variant owner = resolve(key);
	// A replacement can keep both the path and type name but change
	// between a script class and a struct. Only the former also has a
	// bare class key. A script rewritten later can need the replacement.
	if (owner.get_type() == Variant::STRING && !surviving_names.has(key) && earlier_paths.get(key, Variant()) == owner &&
			paths.has(p_name) != earlier_paths.has(p_name) && p_written < int(script_deletions.get(owner, 0))) {
		required_earlier.insert(owner);
	}
	return owner;
}

Error RAHTransactionStore::collect_dependencies(const String &p_path, const Dictionary &p_versions, Array &r_edges, const Dictionary *p_current, RestoreLookup *p_restore) const {
	Array pending{ p_path };
	pending.append_array(r_edges);
	r_edges.clear();
	HashSet<String> seen;
	for (int i = 0; i < pending.size(); i++) {
		const String path = pending[i];
		if (seen.has(path)) {
			continue;
		}
		seen.insert(path);
		if (path != p_path) {
			r_edges.push_back(path);
		}
		Variant version = p_versions.get(path, Variant());
		if (p_restore && p_restore->required_earlier.has(path)) {
			version = p_restore->earlier.get(path, version);
		}
		if (version.get_type() == Variant::NIL) {
			continue;
		}
		const bool script = path.get_extension().to_lower() == "gd";
		const bool changed = p_current && p_current->get(path, Variant()) != version;
		if (!script && !(p_restore && RAHInvariantChecker::is_resource_file(path, changed))) {
			// Never pair a later scene's references with an older script.
			// Historical checks retain the recorded edges for changed resources.
			if (changed) {
				continue;
			}
			String checked;
			if (RAHReadSupport::existing_path(path, checked).is_empty()) {
				pending.append_array(RAHReadSupport::dependencies(checked));
			}
			continue;
		}
		Vector<uint8_t> bytes;
		if (checked_blob(*this, version, bytes) != OK) {
			return ERR_FILE_CORRUPT;
		}
		List<String> references;
		if (!script) {
			saved_native_dependencies(path, bytes, references);
		} else if (!bytes.is_empty()) {
			const String source = String::utf8((const char *)bytes.ptr(), bytes.size());
			RAHReadSupport::ScriptNames names;
			for (const String &literal : RAHReadSupport::source_literals(source, p_restore ? &names : nullptr, p_restore != nullptr)) {
				references.push_back(literal);
			}
			if (p_restore && p_current) {
				const int written = p_restore->script_writes.get(String(version) + path, -1);
				Vector<SavedExpressions> expressions;
				HashSet<StringName> types = saved_type_names(path, source, names.bases, expressions);
				for (SavedExpressions &group : expressions) {
					if (filter_inherited(*this, p_versions, *p_current, *p_restore, group) != OK) {
						return ERR_FILE_CORRUPT;
					}
					for (const auto &ref : group.class_only) {
						if (!group.is_native_member(ref.key)) {
							(ref.value ? names.bases : types).insert(ref.key);
						}
					}
				}
				// A script using both Part.new() and Part.LIMIT needs one class.
				for (const StringName &name : names.bases) {
					types.erase(name);
				}
				for (const HashSet<StringName> *group : { &names.bases, &names.traits, &types }) {
					for (const StringName &name : *group) {
						if (ClassDB::class_exists(name) && ClassDB::is_class_exposed(name)) {
							continue;
						}
						if (group != &names.traits) {
							const ProjectSettings::AutoloadInfo *autoload = ProjectSettings::get_singleton()->get_autoload_list().getptr(name);
							if (autoload && autoload->is_singleton) {
								continue;
							}
						}
						if (index_saved_paths(*this, p_versions, *p_current, *p_restore, true) != OK) {
							return ERR_FILE_CORRUPT;
						}
						if (group != &types && !p_restore->surviving_names.has(name) && p_restore->surviving_names.has(saved_type_key(name))) {
							continue; // Do not restore a class over a surviving global struct.
						}
						const Variant target = group == &types ? p_restore->resolve_type(name, written) : p_restore->resolve(name);
						if (target.get_type() == Variant::STRING) {
							pending.push_back(target);
						}
					}
				}
			}
		}
		for (const String &reference : references) {
			Variant dependency = RAHReadSupport::dependency_resource_path(reference, path);
			if (p_restore && p_current && reference.begins_with("uid://") &&
					(!p_current->has(dependency) || !p_versions.has(dependency))) {
				if (index_saved_paths(*this, p_versions, *p_current, *p_restore, false) != OK) {
					return ERR_FILE_CORRUPT;
				}
				const ResourceUID::ID id = ResourceUID::get_singleton()->text_to_id(reference.get_slice("::", 0));
				dependency = p_restore->resolve(id);
				if (dependency.get_type() == Variant::NIL && !script) {
					dependency = RAHReadSupport::dependency_resource_path(reference.get_slice("::", 2), path);
				}
			}
			if (dependency.get_type() == Variant::STRING) {
				pending.push_back(dependency);
			}
		}
	}
	return OK;
}

Error RAHTransactionStore::removed_dependencies(const Dictionary &p_desired, const Dictionary &p_current, const HashSet<int> &p_selected, HashMap<String, int> &r_removed, HashMap<String, Variant> &r_parsed) const {
	// The earliest selected write determines which version will actually return.
	HashMap<String, int> first;
	for (int i : p_selected) {
		for (const Dictionary &change : Array(Dictionary(log[i])["changes"])) {
			const String path = change["path"];
			if (p_desired.has(path) && p_desired[path] != p_current.get(path, Variant()) &&
					(path.get_extension().to_lower() == "gd" || RAHInvariantChecker::is_resource_file(path, true))) {
				if (!first.has(path) || i < first[path]) {
					first[path] = i;
				}
			}
		}
	}
	if (first.is_empty()) {
		return OK;
	}

	// Keep surviving files at their proposed versions. For missing paths,
	// follow the bytes that undoing the most recent deletion would restore,
	// but only while the path existed at the time of the write.
	Dictionary available = p_desired.duplicate();
	Dictionary script_writes;
	Dictionary script_deletions;
	Dictionary latest;
	HashMap<String, int> deleted;
	Dictionary earlier;
	HashMap<String, int> earlier_deletion;
	for (int i = log.size() - 1; i >= 0 && !first.is_empty(); i--) {
		const Array changes = Dictionary(log[i])["changes"];
		for (const Dictionary &change : changes) {
			const String path = change["path"];
			// Walk backwards to the first deletion and the first appearance of
			// each referring version. Bytes already present at the selected
			// write predate every replacement, even if later written again.
			if (path.get_extension().to_lower() == "gd") {
				if (change["after"].get_type() == Variant::NIL) {
					script_deletions[path] = i;
				} else {
					script_writes[String(change["after"]) + path] = i;
				}
				if (change["before"].get_type() != Variant::NIL) {
					script_writes.erase(String(change["before"]) + path);
				}
			}
			if (p_desired.has(path)) {
				// An overlapping deletion already selected for the cascade
				// may bring back a replacement with the wrong UID.
				if (change["before"].get_type() == Variant::NIL) {
					earlier.erase(path);
					earlier_deletion.erase(path);
				} else if (!p_current.has(path) && !p_selected.has(i) && change["after"].get_type() == Variant::NIL) {
					earlier[path] = change["before"];
					earlier_deletion[path] = i;
				}
				continue;
			}
			if (!p_selected.has(i) && change["after"].get_type() == Variant::NIL) {
				if (!deleted.has(path)) {
					deleted[path] = i;
					latest[path] = change["before"];
				} else {
					// A replacement can have a different UID. Keep the first
					// deletion after this write as well as the last one.
					earlier[path] = change["before"];
					earlier_deletion[path] = i;
				}
			}
			if (change["before"].get_type() == Variant::NIL) {
				available.erase(path);
			} else if (deleted.has(path) && !available.has(path)) {
				available[path] = latest[path];
			}
		}
		if (!p_selected.has(i)) {
			continue;
		}
		Array roots;
		for (const Dictionary &change : changes) {
			const String source = change["path"];
			if (!first.has(source) || first[source] != i) {
				continue;
			}
			first.erase(source);
			roots.push_back(source);
		}
		if (roots.is_empty() || (deleted.is_empty() && earlier_deletion.is_empty())) {
			continue;
		}
		RestoreLookup lookup{ r_parsed, earlier };
		lookup.script_writes = script_writes;
		lookup.script_deletions = script_deletions;
		const String root = roots.pop_front();
		Array edges;
		// A later UID reference can supersede a version already visited by
		// path. Discard that walk's edges before adding any deletions.
		uint32_t previous;
		do {
			previous = lookup.required_earlier.size();
			edges = roots.duplicate();
			const Error error = collect_dependencies(root, available, edges, &p_current, &lookup);
			if (error != OK) {
				return error;
			}
		} while (previous != lookup.required_earlier.size());
		for (const String &path : edges) {
			const bool prior = lookup.required_earlier.has(path);
			auto deletion = [&](const String &p_file) {
				if (prior && earlier_deletion.has(p_file)) {
					return earlier_deletion[p_file];
				}
				return deleted.has(p_file) ? deleted[p_file] : -1;
			};
			const int index = deletion(path);
			if (!available.has(path) || (index < 0 && !prior)) {
				continue;
			}
			// Another selected write may already have followed a replacement.
			// Replan before acting on its dependencies. A separate sidecar
			// deletion can be the only write needed to correct the identity.
			const bool superseded = prior && p_selected.size() > 1 &&
					(p_desired.has(path) || (r_removed.has(path) && index < r_removed[path]));
			bool replan = false;
			for (const String &file : { path, path + ".uid", path + ".import" }) {
				const int write = deletion(file);
				if (!available.has(file) || write < 0 || (file != path && write == index)) {
					continue;
				}
				if (superseded && !replan) {
					r_removed.clear();
					replan = true;
				}
				if (!r_removed.has(file) || write < r_removed[file]) {
					r_removed[file] = write;
				}
			}
			if (replan) {
				return OK;
			}
		}
	}
	return OK;
}

Error RAHTransactionStore::accept(const String &p_tool, const Dictionary &p_arguments, const Dictionary &p_after, const Array &p_changes, const Variant &p_reverts, Dictionary &r_transaction) {
	if (log_needs_repair) {
		return ERR_FILE_CANT_WRITE;
	}
	const String state = OS::get_singleton()->get_environment("RAH_STATE_DIR");
	if (!state.is_empty()) {
		const String handed = state.path_join("../last-handoff");
		if (FileAccess::exists(handed) && DirAccess::remove_absolute(handed) != OK) { return ERR_FILE_CANT_WRITE; }
		if (_write_bytes(state.path_join("../last-transaction"), json_bytes(Time::get_singleton()->get_unix_time_from_system())) != OK) { return ERR_FILE_CANT_WRITE; }
	}
	Dictionary entry;
	entry["id"] = log.size() + 1;
	entry["tool"] = p_tool;
	entry["arguments"] = redact(p_arguments);
	if (p_tool == "interrupted") {
		entry["interrupted_tool"] = redact(p_arguments.get("interrupted_tool", "unknown"));
	}
	entry["time"] = Time::get_singleton()->get_datetime_string_from_system(true);
	entry["changes"] = p_changes;
	// Keep dependency edges as they were when these bytes were accepted. A later
	// delete or rewrite must not erase a dependency conflict from the history.
	Dictionary dependencies;
	for (const Dictionary &change : p_changes) {
		const String path = change["path"];
		if (change["after"].get_type() == Variant::NIL || !FileAccess::exists(path) || !RAHInvariantChecker::tracks_dependencies(path)) {
			continue;
		}
		Array edges;
		const Error dependency_error = collect_dependencies(path, p_after, edges);
		if (dependency_error != OK) {
			return dependency_error;
		}
		dependencies[path] = edges;
	}
	entry["dependencies"] = dependencies;
	entry["script_literals"] = true;
	entry["reverts"] = p_reverts.get_type() == Variant::ARRAY ? Array(p_reverts).duplicate() : Array();
	const String manifest_path = directory.path_join("manifest.json");
	const String temporary = manifest_path + ".new";
	Error error = _write_bytes(temporary, json_bytes(_manifest_record(p_after, log.size() + 1)));
	if (error != OK) {
		return error;
	}
	const String path = directory.path_join("log.jsonl");
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::exists(path) ? FileAccess::READ_WRITE : FileAccess::WRITE, &error);
	if (file.is_null()) {
		DirAccess::remove_absolute(temporary);
		return error;
	}
	const uint64_t old_size = file->get_length();
	file->seek_end();
	const String line = JSON::stringify(entry, "", true);
	const bool stored = file->store_line(line);
	file->flush();
	error = file->get_error();
	if (!stored || file->get_length() != old_size + line.utf8().length() + 1) {
		error = ERR_FILE_CANT_WRITE;
	}
	file->close();
	if (error == OK) {
		error = DirAccess::rename_absolute(temporary, manifest_path);
	}
	if (error != OK) {
		const Error truncated = _truncate_log(old_size);
		log_needs_repair = truncated != OK;
		if (FileAccess::exists(temporary)) {
			DirAccess::remove_absolute(temporary);
		}
		return truncated == OK ? error : truncated;
	}
	// Nothing after the manifest commit may reject this accepted transaction.
	log.push_back(entry);
	manifest = p_after.duplicate();
	initialized = true;
	const String pending = directory.path_join("pending.json");
	if (FileAccess::exists(pending) && DirAccess::remove_absolute(pending) != OK) {
		WARN_PRINT("RAH: accepted transaction retains its pending marker for restart cleanup.");
	}
	r_transaction["id"] = entry["id"];
	Array paths;
	for (const Dictionary &change : p_changes) {
		paths.push_back(change["path"]);
	}
	r_transaction["changed"] = paths;
	return OK;
}
