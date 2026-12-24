/**************************************************************************/
/*  agent_json.cpp                                                        */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#include "agent_json.h"

#include "core/io/json.h"
#include "core/io/resource.h"
#include "core/io/resource_loader.h"
#include "core/math/color.h"
#include "core/object/class_db.h"
#include "core/variant/variant_utility.h"
#include "scene/main/node.h"

#include <cmath>

Variant agent_to_json(const Variant &p_value, int p_depth) {
	if (p_depth > 32) {
		return "<max depth>";
	}
	switch (p_value.get_type()) {
		case Variant::NIL:
		case Variant::BOOL:
		case Variant::INT:
		case Variant::STRING:
			return p_value;
		case Variant::FLOAT: {
			double d = p_value;
			if (std::isnan(d) || std::isinf(d)) {
				return VariantUtilityFunctions::var_to_str(p_value);
			}
			return p_value;
		}
		case Variant::STRING_NAME:
		case Variant::NODE_PATH:
			return String(p_value);
		case Variant::ARRAY: {
			Array in = p_value;
			Array out;
			for (int i = 0; i < in.size(); i++) {
				out.push_back(agent_to_json(in[i], p_depth + 1));
			}
			return out;
		}
		case Variant::DICTIONARY: {
			Dictionary in = p_value;
			Dictionary out;
			for (const KeyValue<Variant, Variant> &kv : in) {
				out[String(kv.key)] = agent_to_json(kv.value, p_depth + 1);
			}
			return out;
		}
		case Variant::PACKED_STRING_ARRAY: {
			PackedStringArray in = p_value;
			Array out;
			for (const String &s : in) {
				out.push_back(s);
			}
			return out;
		}
		case Variant::OBJECT: {
			Object *obj = p_value.get_validated_object();
			if (!obj) {
				return Variant();
			}
			Resource *res = Object::cast_to<Resource>(obj);
			if (res) {
				if (!res->get_path().is_empty() && !res->get_path().contains("::")) {
					return res->get_path();
				}
				Dictionary d;
				d["type"] = res->get_class();
				d["embedded"] = true;
				if (!res->get_name().is_empty()) {
					d["name"] = res->get_name();
				}
				return d;
			}
			Node *n = Object::cast_to<Node>(obj);
			if (n) {
				Dictionary d;
				d["node"] = n->is_inside_tree() ? String(n->get_path()) : String(n->get_name());
				d["type"] = n->get_class();
				return d;
			}
			return obj->get_class();
		}
		default:
			return VariantUtilityFunctions::var_to_str(p_value);
	}
}

static bool _nums(const Array &p_a, int p_count, real_t *r_out) {
	if (p_a.size() != p_count) {
		return false;
	}
	for (int i = 0; i < p_count; i++) {
		Variant::Type t = p_a[i].get_type();
		if (t != Variant::INT && t != Variant::FLOAT) {
			return false;
		}
		r_out[i] = (real_t)(double)p_a[i];
	}
	return true;
}

Variant agent_from_json(const Variant &p_json, Variant::Type p_target, String &r_error) {
	r_error = String();
	const Variant::Type src = p_json.get_type();

	if (p_target == Variant::NIL) {
		// Untyped property: accept Godot literals in strings, else as-is.
		if (src == Variant::STRING) {
			String s = p_json;
			if (s.contains("(") && s.ends_with(")")) {
				Variant v = VariantUtilityFunctions::str_to_var(s);
				if (v.get_type() != Variant::NIL) {
					return v;
				}
			}
		}
		return p_json;
	}

	if (src == Variant::STRING) {
		String s = p_json;
		if (p_target == Variant::STRING) {
			return s;
		}
		if (p_target == Variant::STRING_NAME) {
			return StringName(s);
		}
		if (p_target == Variant::NODE_PATH) {
			return NodePath(s);
		}
		if (p_target == Variant::OBJECT) {
			if (s.is_empty()) {
				return Variant();
			}
			if (s.begins_with("res://") || s.begins_with("uid://") || s.begins_with("user://")) {
				Ref<Resource> res = ResourceLoader::load(s);
				if (res.is_null()) {
					r_error = "Could not load resource: " + s;
					return Variant();
				}
				return res;
			}
			// "SphereMesh()" creates a new embedded resource of that class.
			if (s.ends_with("()")) {
				String cls = s.trim_suffix("()").strip_edges();
				if (ClassDB::class_exists(cls) && ClassDB::can_instantiate(cls) && ClassDB::is_parent_class(cls, "Resource")) {
					return Ref<Resource>(Object::cast_to<Resource>(ClassDB::instantiate(cls)));
				}
			}
			r_error = "Object properties take a res:// path, a new resource like \"SphereMesh()\", or {\"type\":\"SphereMesh\", ...props}; got: " + s;
			return Variant();
		}
		if (p_target == Variant::COLOR && Color::html_is_valid(s)) {
			return Color::html(s);
		}
		Variant v = VariantUtilityFunctions::str_to_var(s);
		if (v.get_type() == p_target) {
			return v;
		}
		if (v.get_type() != Variant::NIL && Variant::can_convert(v.get_type(), p_target)) {
			return VariantUtilityFunctions::type_convert(v, p_target);
		}
		r_error = vformat("Cannot parse \"%s\" as %s. Use JSON numbers/arrays or a Godot literal such as Vector3(1, 2, 3).", s, Variant::get_type_name(p_target));
		return Variant();
	}

	if (src == Variant::ARRAY) {
		Array a = p_json;
		real_t n[16];
		switch (p_target) {
			case Variant::VECTOR2:
				if (_nums(a, 2, n)) {
					return Vector2(n[0], n[1]);
				}
				break;
			case Variant::VECTOR2I:
				if (_nums(a, 2, n)) {
					return Vector2i(n[0], n[1]);
				}
				break;
			case Variant::VECTOR3:
				if (_nums(a, 3, n)) {
					return Vector3(n[0], n[1], n[2]);
				}
				break;
			case Variant::VECTOR3I:
				if (_nums(a, 3, n)) {
					return Vector3i(n[0], n[1], n[2]);
				}
				break;
			case Variant::VECTOR4:
				if (_nums(a, 4, n)) {
					return Vector4(n[0], n[1], n[2], n[3]);
				}
				break;
			case Variant::VECTOR4I:
				if (_nums(a, 4, n)) {
					return Vector4i(n[0], n[1], n[2], n[3]);
				}
				break;
			case Variant::QUATERNION:
				if (_nums(a, 4, n)) {
					return Quaternion(n[0], n[1], n[2], n[3]);
				}
				break;
			case Variant::RECT2:
				if (_nums(a, 4, n)) {
					return Rect2(n[0], n[1], n[2], n[3]);
				}
				break;
			case Variant::RECT2I:
				if (_nums(a, 4, n)) {
					return Rect2i(n[0], n[1], n[2], n[3]);
				}
				break;
			case Variant::COLOR:
				if (_nums(a, 3, n)) {
					return Color(n[0], n[1], n[2]);
				}
				if (_nums(a, 4, n)) {
					return Color(n[0], n[1], n[2], n[3]);
				}
				break;
			case Variant::BASIS:
				if (_nums(a, 9, n)) {
					return Basis(n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[8]);
				}
				break;
			case Variant::TRANSFORM3D:
				if (_nums(a, 12, n)) {
					return Transform3D(n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[8], n[9], n[10], n[11]);
				}
				break;
			case Variant::ARRAY:
				return a;
			default:
				if (Variant::can_convert(Variant::ARRAY, p_target)) {
					return VariantUtilityFunctions::type_convert(a, p_target);
				}
				break;
		}
		r_error = vformat("Array %s does not fit %s.", JSON::stringify(a), Variant::get_type_name(p_target));
		return Variant();
	}

	if (src == Variant::DICTIONARY && p_target == Variant::OBJECT) {
		Dictionary d = p_json;
		String cls = d.get("type", "");
		if (!ClassDB::class_exists(cls) || !ClassDB::can_instantiate(cls) || !ClassDB::is_parent_class(cls, "Resource")) {
			r_error = "{\"type\": ...} must name an instantiable Resource class, got " + cls;
			return Variant();
		}
		Ref<Resource> res = Object::cast_to<Resource>(ClassDB::instantiate(cls));
		for (const KeyValue<Variant, Variant> &kv : d) {
			if (String(kv.key) == "type") {
				continue;
			}
			String e = agent_set_property(res.ptr(), StringName(String(kv.key)), kv.value);
			if (!e.is_empty()) {
				r_error = cls + "." + e;
				return Variant();
			}
		}
		return res;
	}
	if (src == p_target) {
		return p_json;
	}
	if (Variant::can_convert(src, p_target)) {
		return VariantUtilityFunctions::type_convert(p_json, p_target);
	}
	r_error = vformat("Cannot convert %s to %s.", Variant::get_type_name(src), Variant::get_type_name(p_target));
	return Variant();
}

String agent_set_property(Object *p_obj, const StringName &p_prop, const Variant &p_json) {
	ERR_FAIL_NULL_V(p_obj, "null object");
	bool found = false;
	Variant::Type target = Variant::NIL;
	List<PropertyInfo> plist;
	p_obj->get_property_list(&plist);
	for (const PropertyInfo &pi : plist) {
		if (pi.name == p_prop) {
			found = true;
			target = pi.type;
			break;
		}
	}
	if (!found) {
		// Sub-properties such as "position:x" or theme overrides.
		bool valid = false;
		p_obj->get(p_prop, &valid);
		if (!valid && !String(p_prop).contains(":") && !String(p_prop).contains("/")) {
			return vformat("%s has no property \"%s\".", p_obj->get_class(), p_prop);
		}
	}
	String err;
	Variant v = agent_from_json(p_json, target, err);
	if (!err.is_empty()) {
		return vformat("%s: %s", p_prop, err);
	}
	bool valid = false;
	if (String(p_prop).contains(":")) {
		p_obj->set_indexed(NodePath(String(p_prop)).get_as_property_path().get_subnames(), v, &valid);
	} else {
		p_obj->set(p_prop, v, &valid);
	}
	if (!valid) {
		return vformat("Could not set %s.%s.", p_obj->get_class(), p_prop);
	}
	return String();
}

String agent_json_stringify(const Variant &p_value) {
	return JSON::stringify(agent_to_json(p_value), "", false);
}

// JSON text that strict parsers accept: raw control characters inside
// strings (from game output) are written as \u00XX escapes.
String agent_json_text(const Variant &p_value, const String &p_indent) {
	String s = JSON::stringify(p_value, p_indent, false);
	bool clean = true;
	for (int i = 0; i < s.length(); i++) {
		if (s[i] < 0x20 && s[i] != '\n') {
			clean = false;
			break;
		}
	}
	if (clean && (p_indent.length() > 0 || s.find_char('\n') < 0)) {
		return s;
	}
	String out;
	for (int i = 0; i < s.length(); i++) {
		char32_t c = s[i];
		if (c < 0x20 && !(c == '\n' && p_indent.length() > 0)) {
			out += vformat("\\u%04x", (int)c);
		} else {
			out += c;
		}
	}
	return out;
}
