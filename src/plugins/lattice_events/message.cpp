#include "message.h"

#include "iterator.h"
#include "plugin_support.h"

#include <math.h>
#include <string.h>

namespace em = anduril::entitymanager::v1;
using google::protobuf::Descriptor;
using google::protobuf::FieldDescriptor;
using google::protobuf::Message;

/* Protobuf submessages need not be adjacent in memory. Store descriptor
 * indexes and repeated indexes so a copied view contains no pointers.
 */
struct coordinate {
	int field;
	int item;
};

struct message_view {
	unsigned depth;
	coordinate steps[LATTICE_PATH_LIMIT];
};

static const sp_type_descriptor message_type = {
	"lattice.message", SP_LITERAL_NONE, nullptr};
static const sp_type_memory message_memory = {
	sizeof(message_view), alignof(message_view)};

size_t lattice_message_size()
{
	return sizeof(message_view);
}

static void destroy_message(void *data)
{
	delete static_cast<em::EntityEvent *>(data);
}

sp_value *lattice_message_root(em::EntityEvent *event, sp_backing **owner,
	sp_diagnostic *diag)
{
	*owner = sp_backing_create_class(event, destroy_message, 0);
	if (!*owner) {
		delete event;
		sp_fail(diag, "could not retain decoded Lattice update");
		return nullptr;
	}

	const message_view root = {};
	sp_value *value = sp_make_backed_object_class(&message_type,
		&message_memory, &root, *owner, 1);
	if (!value) {
		sp_backing_release(*owner);
		*owner = nullptr;
		sp_fail(diag, "could not allocate Lattice message view");
	}
	return value;
}

static const char *field_type(const FieldDescriptor *field)
{
	switch (field->cpp_type()) {
	case FieldDescriptor::CPPTYPE_BOOL:
		return "bool";
	case FieldDescriptor::CPPTYPE_INT32:
	case FieldDescriptor::CPPTYPE_INT64:
		return "i64";
	case FieldDescriptor::CPPTYPE_UINT32:
	case FieldDescriptor::CPPTYPE_UINT64:
		return "u64";
	case FieldDescriptor::CPPTYPE_ENUM:
		return "enum";
	case FieldDescriptor::CPPTYPE_FLOAT:
	case FieldDescriptor::CPPTYPE_DOUBLE:
		return "f64";
	case FieldDescriptor::CPPTYPE_STRING:
		return field->type() == FieldDescriptor::TYPE_BYTES ?
			"octets" : "text";
	case FieldDescriptor::CPPTYPE_MESSAGE:
		return "lattice.message";
	}
	return "";
}

static sp_status resolve_fields(const Descriptor *descriptor, const char *path,
	bool scope, bool repeated, const FieldDescriptor **fields,
	size_t *count, sp_diagnostic *diag)
{
	const char *start = path;
	for (;;) {
		if (*count == LATTICE_PATH_LIMIT)
			return sp_fail(diag, "Lattice path exceeds parser "
				"nesting limit");
		const char *dot = strchr(start, '.');
		size_t length = dot ? size_t(dot - start) : strlen(start);
		const FieldDescriptor *field = descriptor ?
			descriptor->FindFieldByName({start, length}) : nullptr;
		if (!field)
			return sp_fail(diag, "unknown Lattice field in %s",
				path);
		if (field->is_repeated() && !scope && (dot || !repeated))
			return sp_fail(diag, "Lattice path %s selects a "
				"repeated field; use Each Item", path);
		if (dot && field->cpp_type() !=
		    FieldDescriptor::CPPTYPE_MESSAGE)
			return sp_fail(diag, "Lattice path %s crosses a "
				"scalar field", path);
		fields[(*count)++] = field;
		if (!dot) {
			if (repeated && !field->is_repeated())
				return sp_fail(diag, "Each Item requires a "
					"repeated or map field");
			return SP_OK;
		}
		descriptor = field->message_type();
		start = dot + 1;
	}
}

static void select_component(const char *name,
	const FieldDescriptor **component, bool *all_components)
{
	*component = nullptr;
	*all_components = !strcmp(name, ".");
	if (*all_components || strncmp(name, "entity", sizeof("entity") - 1) ||
	    name[sizeof("entity") - 1] && name[sizeof("entity") - 1] != '.')
		return;
	const char *next = name + sizeof("entity") - 1;
	if (!*next) {
		*all_components = true;
		return;
	}
	++next;
	const char *dot = strchr(next, '.');
	size_t length = dot ? static_cast<size_t>(dot - next) : strlen(next);
	const auto *entity = em::Entity::descriptor();
	const auto *field = entity->FindFieldByName({next, length});
	if (field && field->cpp_type() == FieldDescriptor::CPPTYPE_MESSAGE)
		*component = field;
}

static sp_status resolve_settings(yyjson_val *settings, bool repeated,
	const char *type, lattice_path *path, sp_diagnostic *diag)
{
	*path = {};
	path->scope = em::EntityEvent::descriptor();
	path->max_bytes = SIZE_MAX;
	yyjson_val *limit = yyjson_obj_get(settings, "max_bytes");
	if (limit) {
		if (!yyjson_is_uint(limit) ||
		    yyjson_get_uint(limit) >= SIZE_MAX)
			return sp_fail(diag, "invalid Lattice max_bytes");
		path->max_bytes = yyjson_get_uint(limit);
	}
	yyjson_val *scope = yyjson_obj_get(settings, "scope");
	size_t scope_depth = 0;
	if (scope) {
		const char *name = sp_string(scope);
		if (!name || !*name)
			return sp_fail(diag, "invalid Lattice scope");
		if (resolve_fields(path->scope, name, true, false,
				path->fields, &scope_depth, diag) != SP_OK)
			return SP_ERROR;
		const auto *field = path->fields[scope_depth - 1];
		path->scope = field->message_type();
		if (!path->scope) {
			if (!field->is_repeated())
				return sp_fail(diag, "Lattice scalar scope "
					"must name a repeated item");
			path->scalar_scope = field;
		}
	}

	const char *name = sp_string(yyjson_obj_get(settings, "path"));
	if (!name || !*name)
		return sp_fail(diag, "Lattice path is required");
	select_component(scope ? sp_string(scope) : name, &path->component,
		&path->all_components);
	const FieldDescriptor *field = path->scalar_scope;
	if (strcmp(name, ".")) {
		if (resolve_fields(path->scope, name, false, repeated,
				path->fields, &path->count, diag) != SP_OK)
			return SP_ERROR;
		if (scope_depth + path->count > LATTICE_PATH_LIMIT)
			return sp_fail(diag, "Lattice path exceeds parser "
				"nesting limit");
		field = path->fields[path->count - 1];
	} else if (repeated) {
		return sp_fail(diag, "Each Item requires a collection path");
	}
	const char *actual = field ? field_type(field) : "lattice.message";
	if (type && strcmp(type, actual))
		return sp_fail(diag, "Lattice path %s has type %s, expected %s",
			name, actual, type);
	return SP_OK;
}

sp_status lattice_resolve_path(sp_settings settings, bool repeated,
	const char *type, lattice_path *path, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(settings);
	sp_status status = resolve_settings(yyjson_doc_get_root(doc), repeated,
		type, path, diag);
	yyjson_doc_free(doc);
	return status;
}

/* The root is represented by its message and no field. For a repeated
 * scalar, keep its parent and index so reflection can read it directly.
 */
struct selection {
	const Message *parent;
	const FieldDescriptor *field;
	int index;
};

static const Message *selected_message(const selection &selected)
{
	if (!selected.field)
		return selected.parent;
	if (selected.field->cpp_type() != FieldDescriptor::CPPTYPE_MESSAGE)
		return nullptr;
	const Message &parent = *selected.parent;
	const auto *reflection = parent.GetReflection();
	return selected.index < 0 ?
		&reflection->GetMessage(parent, selected.field) :
		&reflection->GetRepeatedMessage(parent, selected.field,
			selected.index);
}

static const message_view *view_of(const sp_value *input)
{
	return static_cast<const message_view *>(
		sp_get_object(input, message_type.name));
}

static sp_status select_field(const sp_value *input, const lattice_path *path,
	selection *selected, sp_diagnostic *diag)
{
	auto *view = view_of(input);
	auto *root = static_cast<const em::EntityEvent *>(
		sp_unsafe_get_backing(input, message_type.name));
	if (!view || !root || view->depth > LATTICE_PATH_LIMIT)
		return sp_fail(diag, "invalid Lattice message view");
	*selected = {root, nullptr, -1};
	for (unsigned i = 0; i < view->depth; ++i) {
		const Message *message = selected_message(*selected);
		const coordinate &step = view->steps[i];
		const auto *field = message->GetDescriptor()->field(step.field);
		*selected = {message, field, step.item};
	}

	const Message *message = selected_message(*selected);
	if (path->scalar_scope ? selected->field != path->scalar_scope :
	    !message || message->GetDescriptor() != path->scope)
		return sp_fail(diag, "Lattice message does not match scope");
	for (size_t i = 0; i < path->count; ++i) {
		const auto *field = path->fields[i];
		const auto *reflection = message->GetReflection();
		if (!field->is_repeated() && field->has_presence() &&
		    !reflection->HasField(*message, field)) {
			*selected = {};
			return SP_OK;
		}
		*selected = {message, field, -1};
		if (i + 1 < path->count)
			message = &reflection->GetMessage(*message, field);
	}
	return SP_OK;
}

sp_status lattice_collection_size(const sp_value *input,
	const lattice_path *path, int *count, sp_diagnostic *diag)
{
	*count = 0;
	if (!input)
		return SP_OK;
	selection selected;
	if (select_field(input, path, &selected, diag) != SP_OK)
		return SP_ERROR;
	if (selected.parent)
		*count = selected.parent->GetReflection()->FieldSize(
			*selected.parent, selected.field);
	return SP_OK;
}

static sp_value *child_view(const sp_value *input, const lattice_path *path,
	int index, size_t value_class, sp_diagnostic *diag)
{
	message_view view = *view_of(input);
	if (path->count > LATTICE_PATH_LIMIT - view.depth) {
		sp_fail(diag, "Lattice view exceeds parser nesting limit");
		return nullptr;
	}
	for (size_t i = 0; i < path->count; ++i)
		view.steps[view.depth++] = {path->fields[i]->index(), -1};
	if (index >= 0)
		view.steps[view.depth - 1].item = index;
	sp_backing *backing = sp_unsafe_get_backing_handle(input,
		message_type.name);
	sp_value *value = sp_make_backed_object_class(&message_type,
		&message_memory, &view, backing, value_class);
	if (!value)
		sp_fail(diag, "could not allocate Lattice child view");
	return value;
}

sp_value *lattice_item_view(const sp_value *input, const lattice_path *path,
	int index, size_t value_class, sp_diagnostic *diag)
{
	return child_view(input, path, index, value_class, diag);
}

static sp_value *read_bytes(const selection &s, const lattice_path *path,
	sp_diagnostic *diag)
{
	const auto *r = s.parent->GetReflection();
	std::string scratch;
	const std::string &bytes = s.index < 0 ?
		r->GetStringReference(*s.parent, s.field, &scratch) :
		r->GetRepeatedStringReference(*s.parent, s.field, s.index,
			&scratch);
	if (bytes.size() > path->max_bytes) {
		sp_fail(diag, "Lattice field exceeds max_bytes");
		return nullptr;
	}
	const char *type = field_type(s.field);
	if (sp_output_is_buffered(0))
		return sp_buffer_copy_bytes(type, bytes.data(), bytes.size(),
			1, diag);
	return s.field->type() == FieldDescriptor::TYPE_BYTES ?
		sp_make_octets_class(bytes.data(), bytes.size(), 1) :
		sp_make_text_class(bytes.data(), bytes.size(), 1);
}

static sp_value *read_scalar(const selection &s, const lattice_path *path,
	sp_diagnostic *diag)
{
	const auto *r = s.parent->GetReflection();
	const auto &message = *s.parent;
	const auto *field = s.field;
	const int i = s.index;
	switch (field->cpp_type()) {
	case FieldDescriptor::CPPTYPE_BOOL:
		return sp_make_bool_class(i < 0 ? r->GetBool(message, field) :
			r->GetRepeatedBool(message, field, i), 1);
	case FieldDescriptor::CPPTYPE_INT32:
		return sp_make_i64_class(i < 0 ? r->GetInt32(message, field) :
			r->GetRepeatedInt32(message, field, i), 1);
	case FieldDescriptor::CPPTYPE_INT64:
		return sp_make_i64_class(i < 0 ? r->GetInt64(message, field) :
			r->GetRepeatedInt64(message, field, i), 1);
	case FieldDescriptor::CPPTYPE_UINT32:
		return sp_make_u64_class(i < 0 ? r->GetUInt32(message, field) :
			r->GetRepeatedUInt32(message, field, i), 1);
	case FieldDescriptor::CPPTYPE_UINT64:
		return sp_make_u64_class(i < 0 ? r->GetUInt64(message, field) :
			r->GetRepeatedUInt64(message, field, i), 1);
	case FieldDescriptor::CPPTYPE_ENUM:
		return sp_make_i64_class(i < 0 ?
			r->GetEnumValue(message, field) :
			r->GetRepeatedEnumValue(message, field, i), 1);
	case FieldDescriptor::CPPTYPE_FLOAT:
	case FieldDescriptor::CPPTYPE_DOUBLE: {
		double number;
		if (field->cpp_type() == FieldDescriptor::CPPTYPE_FLOAT)
			number = i < 0 ? r->GetFloat(message, field) :
				r->GetRepeatedFloat(message, field, i);
		else
			number = i < 0 ? r->GetDouble(message, field) :
				r->GetRepeatedDouble(message, field, i);
		if (!isfinite(number)) {
			sp_fail(diag, "Lattice value exceeds finite f64 range");
			return nullptr;
		}
		return sp_make_f64_class(number, 1);
	}
	case FieldDescriptor::CPPTYPE_STRING:
		return read_bytes(s, path, diag);
	case FieldDescriptor::CPPTYPE_MESSAGE:
		break;
	}
	return nullptr;
}

static sp_status read_field(void *state, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	if (!in[0])
		return SP_OK;
	const auto *path = static_cast<const lattice_path *>(state);
	selection selected;
	if (select_field(in[0], path, &selected, diag) != SP_OK)
		return SP_ERROR;
	if (!selected.parent)
		return SP_OK;
	sp_value *value = !selected.field || selected.field->cpp_type() ==
		FieldDescriptor::CPPTYPE_MESSAGE ?
		child_view(in[0], path, -1, 1, diag) :
		read_scalar(selected, path, diag);
	if (!value) {
		if (diag && !*diag->text)
			sp_fail(diag, "could not create Lattice field value");
		return SP_ERROR;
	}
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status prepare_path(void **out, sp_settings settings,
	const char *type, sp_diagnostic *diag)
{
	auto *path = static_cast<lattice_path *>(
		sp_allocate_class(0, sizeof(lattice_path)));
	if (!path)
		return sp_fail(diag, "could not allocate Lattice accessor");
	*out = path;
	return lattice_resolve_path(settings, false, type, path, diag);
}

struct enum_match {
	int value;
};

static sp_status prepare_enum_match(void **out, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *state = static_cast<enum_match *>(
		sp_allocate_class(0, sizeof(enum_match)));
	if (!state)
		return sp_fail(diag, "could not allocate Lattice enum matcher");
	yyjson_doc *doc = sp_parse(settings);
	yyjson_val *root = yyjson_doc_get_root(doc);
	const char *symbol = sp_string(yyjson_obj_get(root, "symbol"));
	lattice_path path = {};
	sp_status status = lattice_resolve_path(settings, false, "enum", &path,
		diag);
	if (status != SP_OK) {
		yyjson_doc_free(doc);
		sp_deallocate(state);
		return status;
	}
	const FieldDescriptor *field = path.count ? path.fields[path.count - 1] :
		path.scalar_scope;
	const auto *value = field && symbol ?
		field->enum_type()->FindValueByName(symbol) : nullptr;
	if (!symbol || !*symbol || !value)
		status = sp_fail(diag, "unknown Lattice enum symbol %s",
			symbol ? symbol : "(missing)");
	yyjson_doc_free(doc);
	if (status != SP_OK) {
		sp_deallocate(state);
		return status;
	}
	state->value = value->number();
	*out = state;
	return SP_OK;
}

static sp_status match_enum(void *state, uint64_t,
	const sp_value *const *in, size_t, sp_emit emit, void *context,
	sp_diagnostic *)
{
	const auto *match = static_cast<const enum_match *>(state);
	return sp_emit_owned(emit, context, 0,
		sp_make_bool_class(sp_get_i64(in[0]) == match->value, 1));
}

static sp_status plan_enum_match(sp_settings, const char *const *,
	const sp_value_bound *, size_t input_count, const char *const *,
	sp_value_bound *outputs, size_t output_count, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	if (input_count != 1 || output_count != 1)
		return sp_fail(diag, "invalid Lattice enum matcher ports");
	*memory = {};
	outputs[0] = {true, 0};
	return sp_plan_borrowed_input(0) && sp_plan_fresh_output(0, 0) ?
		SP_OK : SP_ERROR;
}

static sp_status plan_accessor(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *outputs,
	sp_value_bound *bounds, size_t, sp_action_memory *memory,
	sp_diagnostic *diag)
{
	*memory = {};
	const char *type = outputs[0];
	size_t bytes = 0;
	if (!strcmp(type, "lattice.message")) {
		bytes = sizeof(message_view);
	} else {
		sp_plan_borrowed_input(0);
		if (!strcmp(type, "octets") || !strcmp(type, "text")) {
			size_t capacity = sp_plan_buffered_output(0);
			lattice_path path;
			if (lattice_resolve_path(settings, false, type, &path,
				    diag) != SP_OK)
				return SP_ERROR;
			bytes = path.max_bytes;
			if (capacity && capacity < bytes)
				bytes = capacity;
			if (bytes == SIZE_MAX)
				return sp_fail(diag, "Lattice %s requires "
					"max_bytes before flow version 3",
					type);
		}
	}
	bounds[0] = {true, bytes};
	return sp_plan_fresh_output(1, 0) ? SP_OK : SP_ERROR;
}

static const sp_port message_input[] = {
	{"message", "lattice.message", SP_OPTIONAL}};
static const sp_setting path_settings[] = {
	{"path", "text", 1}, {"scope", "text", 0}, {"max_bytes", "u64", 0}};
static const sp_port enum_match_input[] = {{"value", "i64", 0}};
static const sp_port enum_match_output[] = {{"matches", "bool", 0}};
static const sp_setting enum_match_settings[] = {
	{"path", "text", 1}, {"scope", "text", 0}, {"symbol", "text", 1}};
static const sp_action enum_match_action = {
	"lattice.enum.matches", "Lattice Enum Matches", enum_match_input,
	SP_COUNT(enum_match_input), enum_match_output, SP_COUNT(enum_match_output),
	enum_match_settings, SP_COUNT(enum_match_settings), 0, prepare_enum_match,
	nullptr, match_enum, sp_deallocate};

#define ACCESSOR(id, label, kind, port, settings_count)			\
	{"lattice.get." id, "Lattice " label, message_input, 1, port, 1, \
	 path_settings, settings_count, 0, \
	 [](void **out, sp_settings settings, const sp_value *const *,	\
		 size_t, sp_diagnostic *diag) {				\
		return prepare_path(out, settings, kind, diag);		\
	 }, nullptr, read_field, sp_deallocate}

static const sp_port bool_out = {"value", "bool", SP_OPTIONAL};
static const sp_port signed_out = {"value", "i64", SP_OPTIONAL};
static const sp_port unsigned_out = {"value", "u64", SP_OPTIONAL};
static const sp_port real_out = {"value", "f64", SP_OPTIONAL};
static const sp_port text_out = {"value", "text", SP_OPTIONAL};
static const sp_port bytes_out = {"value", "octets", SP_OPTIONAL};
static const sp_port message_out = {"value", "lattice.message", SP_OPTIONAL};
static const sp_action accessors[] = {
	ACCESSOR("bool", "Boolean", "bool", &bool_out, 2),
	ACCESSOR("i64", "Signed Integer", "i64", &signed_out, 2),
	ACCESSOR("u64", "Unsigned Integer", "u64", &unsigned_out, 2),
	ACCESSOR("enum", "Enum", "enum", &signed_out, 2),
	ACCESSOR("f64", "Real", "f64", &real_out, 2),
	ACCESSOR("text", "Text", "text", &text_out, 3),
	ACCESSOR("bytes", "Bytes", "octets", &bytes_out, 3),
	ACCESSOR("message", "Submessage", "lattice.message", &message_out, 2)
};
#undef ACCESSOR

extern "C" __attribute__((visibility("default")))
bool lattice_accessor_action(const sp_action *action)
{
	for (const auto &accessor : accessors)
		if (action == &accessor)
			return true;
	return false;
}

extern "C" __attribute__((visibility("default")))
sp_status lattice_accessor_subscription(const sp_action *action,
	sp_settings settings, char *component, size_t capacity,
	bool *all_components, sp_diagnostic *diag)
{
	if (!lattice_accessor_action(action) || !component || !capacity ||
		!all_components)
		return sp_fail(diag, "unsupported Lattice sub-card action");
	lattice_path path = {};
	sp_status status = lattice_resolve_path(settings, false, nullptr, &path,
		diag);
	if (status != SP_OK)
		return status;
	component[0] = 0;
	if (path.component) {
		auto name = path.component->name();
		if (name.size() >= capacity)
			return sp_fail(diag, "Lattice component name is too long");
		memcpy(component, name.data(), name.size());
		component[name.size()] = 0;
	}
	*all_components = path.all_components;
	return SP_OK;
}

sp_status lattice_message_register(const sp_host_v5 *host)
{
	void *context = host->context;
	if (host->add_type(context, &message_type) != SP_OK ||
	    host->add_type_memory(context, &message_type, &message_memory) !=
		    SP_OK ||
	    host->add_backing_destructor(context, destroy_message) != SP_OK)
		return SP_ERROR;

	static const sp_allocation_class accessor_classes[] = {
		{sizeof(lattice_path), 1, 0}, {SP_ALLOCATION_CLASS_OUTPUT, 0, 1}
	};
	static const sp_allocation_class enum_match_classes[] = {
		{sizeof(enum_match), 1, 0}, {SP_ALLOCATION_CLASS_OUTPUT, 0, 1}
	};
	const sp_action_memory memory = {};
	for (const auto &action : accessors) {
		if (host->add_action(context, &action) != SP_OK ||
		    host->add_action_memory(context, &action, &memory) !=
			    SP_OK ||
		    host->add_memory_plan(context, &action, plan_accessor) !=
			    SP_OK ||
		    host->add_allocation_classes(context, &action, accessor_classes,
			    SP_COUNT(accessor_classes)) != SP_OK ||
		    host->require_class_outputs(context, &action) != SP_OK ||
		    host->require_class_allocations(context, &action) != SP_OK)
			return SP_ERROR;
	}
	if (host->add_action(context, &enum_match_action) != SP_OK ||
	    host->add_action_memory(context, &enum_match_action, &memory) !=
		    SP_OK ||
	    host->add_memory_plan(context, &enum_match_action, plan_enum_match) !=
		    SP_OK ||
	    host->add_allocation_classes(context, &enum_match_action,
		    enum_match_classes, SP_COUNT(enum_match_classes)) != SP_OK ||
	    host->require_class_outputs(context, &enum_match_action) != SP_OK ||
	    host->require_class_allocations(context, &enum_match_action) != SP_OK)
		return SP_ERROR;
	return lattice_iterator_register(host);
}
