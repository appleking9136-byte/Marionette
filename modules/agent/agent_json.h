/**************************************************************************/
/*  agent_json.h                                                          */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/* Conversions between Godot Variants and the JSON an AI writes/reads.    */
/*                                                                        */
/* Output: bool/int/float/String stay native. Math types become Godot     */
/* literals ("Vector3(1, 2, 3)"). Resources become their res:// path.     */
/* Input: native JSON, arrays of numbers for vectors/colors, "#rrggbb",   */
/* Godot literals, and res:// / uid:// paths for resources.               */
/**************************************************************************/

#pragma once

#include "core/object/object.h"
#include "core/variant/variant.h"

Variant agent_to_json(const Variant &p_value, int p_depth = 0);
Variant agent_from_json(const Variant &p_json, Variant::Type p_target, String &r_error);

// Sets a property on an object, converting from JSON using the property's
// declared type. Returns an empty string on success, else an error message.
String agent_set_property(Object *p_obj, const StringName &p_prop, const Variant &p_json);

String agent_json_stringify(const Variant &p_value);
String agent_json_text(const Variant &p_value, const String &p_indent = "");
