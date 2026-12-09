#include "internal.h"
#include "io_plugin.h"
#include "json_value.h"
#include "tak_plugin.h"
#include "vmf_plugin.h"
#include "xml_plugin.h"

#include <stream_pipeline/json_plugin.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct registration {
	sp_registry *registry;
	size_t first_action;
	size_t first_type;
	bool failed;
};

static size_t action_index(
	const sp_registry *registry, const sp_action *action)
{
	for (size_t i = 0; i < registry->count; ++i)
		if (registry->actions[i] == action)
			return i;
	return registry->count;
}

const sp_producer *sp_registry_producer(
	const sp_registry *registry, const sp_action *action)
{
	size_t i = action_index(registry, action);
	return i == registry->count ? nullptr : registry->producers[i];
}

const sp_action_memory *sp_registry_action_memory(
	const sp_registry *registry, const sp_action *action)
{
	size_t i = action_index(registry, action);
	return i < registry->count && registry->has_action_memory[i] ?
		registry->action_memory + i : nullptr;
}

const sp_type_memory *sp_registry_type_memory(
	const sp_registry *registry, const char *name)
{
	for (size_t i = 0; i < registry->type_count; ++i)
		if (registry->has_type_memory[i] &&
			!strcmp(name, registry->types[i]->name))
			return registry->type_memory + i;
	return nullptr;
}

const sp_type_descriptor *sp_registry_find_type(
	const sp_registry *registry, const char *name)
{
	if (!registry || !name)
		return nullptr;
	for (size_t i = 0; i < registry->type_count; ++i)
		if (!strcmp(name, registry->types[i]->name))
			return registry->types[i];
	return nullptr;
}

bool sp_registry_type(const sp_registry *registry, const char *name)
{
	if (!name || strlen(name) > SP_TYPE_MAX_BYTES)
		return false;
	char item[SP_TYPE_MAX_BYTES + 1];
	if (sp_item_type(name, item, sizeof(item)))
		return sp_registry_type(registry, item);
	if (sp_core_type(name) || sp_registry_find_type(registry, name))
		return true;
	for (size_t i = 0; registry && i < registry->legacy_count; ++i)
		if (!strcmp(name, registry->legacy_types[i]))
			return true;
	return false;
}

bool sp_callable(const sp_action *action)
{
	return !(action->flags & SP_SOURCE) && !action->open &&
	       action->invoke && action->output_count;
}

static bool port_type(const char *type, bool input)
{
	return type && (sp_type(type) || !strcmp(type, "$type") ||
			       !strcmp(type, "$type[]") ||
			       (input && !strcmp(type, "any")));
}

static bool ports_valid(const sp_port *ports, size_t count, bool input)
{
	if (count > SP_PORT_LIMIT || (count && !ports))
		return false;
	for (size_t i = 0; i < count; ++i) {
		const sp_port *port = ports + i;
		if (!port->name || !*port->name || strlen(port->name) > 63 ||
			strchr(port->name, '.') ||
			!port_type(port->type, input) ||
			(port->flags & ~(SP_OPTIONAL | SP_INDEXED)) ||
			(!input && port->flags))
			return false;
		for (size_t j = 0; j < i; ++j)
			if (!strcmp(port->name, ports[j].name))
				return false;
	}
	return true;
}

static sp_status record_action(sp_registry *registry, const sp_action *action,
	const sp_producer *producer)
{
	if (!action || !action->name || !*action->name || !action->label ||
		(!!action->invoke == !!producer) ||
		(producer && (!producer->poll || !action->output_count ||
			(action->flags & SP_STARTUP))) ||
		registry->count == SP_COUNT(registry->actions) ||
		(action->flags & ~(SP_SOURCE | SP_STARTUP)) ||
		((action->flags & SP_SOURCE) &&
			(action->input_count ||
				(action->flags & SP_STARTUP))) ||
		((action->flags & SP_STARTUP) && action->open) ||
		action->setting_count > SP_PORT_LIMIT ||
		(action->setting_count && !action->settings) ||
		!ports_valid(action->inputs, action->input_count, true) ||
		!ports_valid(action->outputs, action->output_count, false))
		return SP_ERROR;
	for (size_t i = 0; i < action->setting_count; ++i) {
		const sp_setting *setting = action->settings + i;
		if (!setting->name || !*setting->name ||
			!sp_type(setting->type))
			return SP_ERROR;
		for (size_t j = 0; j < i; ++j)
			if (!strcmp(setting->name, action->settings[j].name))
				return SP_ERROR;
	}
	for (size_t i = 0; i < registry->count; ++i)
		if (!strcmp(action->name, registry->actions[i]->name))
			return SP_ERROR;
	size_t index = registry->count++;
	registry->actions[index] = action;
	registry->producers[index] = producer;
	registry->has_action_memory[index] = false;
	return SP_OK;
}

static sp_status add_action(void *context, const sp_action *action)
{
	auto *transaction = static_cast<registration *>(context);
	if (transaction->failed)
		return SP_ERROR;
	sp_status result =
		record_action(transaction->registry, action, nullptr);
	transaction->failed = result != SP_OK;
	return result;
}

static sp_status add_producer(void *context, const sp_producer *producer)
{
	auto *transaction = static_cast<registration *>(context);
	if (transaction->failed)
		return SP_ERROR;
	sp_status result = producer ? record_action(transaction->registry,
		&producer->action, producer) : SP_ERROR;
	transaction->failed = result != SP_OK;
	return result;
}

static sp_status add_action_memory(void *context, const sp_action *action,
	const sp_action_memory *memory)
{
	auto *transaction = static_cast<registration *>(context);
	sp_registry *registry = transaction->registry;
	size_t i = action_index(registry, action);
	if (transaction->failed || !memory || i == registry->count ||
		i < transaction->first_action ||
		registry->has_action_memory[i]) {
		transaction->failed = true;
		return SP_ERROR;
	}
	registry->action_memory[i] = *memory;
	registry->has_action_memory[i] = true;
	return SP_OK;
}

static sp_status record_type(
	sp_registry *registry, const sp_type_descriptor *type)
{
	if (!type || !sp_type_name(type->name) || sp_core_type(type->name) ||
		!strcmp(type->name, "any"))
		return SP_ERROR;
	sp_literal_form form = type->literal_form;
	if (form < SP_LITERAL_NONE || form > SP_LITERAL_TEXT ||
		(!!type->parse_literal != (form != SP_LITERAL_NONE)))
		return SP_ERROR;
	const sp_type_descriptor *registered =
		sp_registry_find_type(registry, type->name);
	if (registered)
		return registered == type ? SP_OK : SP_ERROR;
	if (sp_registry_type(registry, type->name) ||
		registry->type_count == SP_COUNT(registry->types))
		return SP_ERROR;
	size_t index = registry->type_count++;
	registry->types[index] = type;
	registry->has_type_memory[index] = false;
	return SP_OK;
}

static sp_status add_type(void *context, const sp_type_descriptor *type)
{
	auto *transaction = static_cast<registration *>(context);
	if (transaction->failed)
		return SP_ERROR;
	sp_status result = record_type(transaction->registry, type);
	transaction->failed = result != SP_OK;
	return result;
}

static sp_status add_type_memory(void *context, const sp_type_descriptor *type,
	const sp_type_memory *memory)
{
	auto *transaction = static_cast<registration *>(context);
	sp_registry *registry = transaction->registry;
	if (!transaction->failed && memory && memory->alignment &&
		memory->alignment <= alignof(max_align_t) &&
		!(memory->alignment & (memory->alignment - 1))) {
		for (size_t i = 0; i < registry->type_count; ++i) {
			if (registry->types[i] != type)
				continue;
			if (registry->has_type_memory[i]) {
				const sp_type_memory *old =
					registry->type_memory + i;
				if (old->size == memory->size &&
					old->alignment == memory->alignment)
					return SP_OK;
			} else if (i >= transaction->first_type) {
				registry->type_memory[i] = *memory;
				registry->has_type_memory[i] = true;
				return SP_OK;
			}
			break;
		}
	}
	transaction->failed = true;
	return SP_ERROR;
}

static bool remember_legacy_type(sp_registry *registry, const char *name)
{
	char item[SP_TYPE_MAX_BYTES + 1];
	if (sp_item_type(name, item, sizeof(item)))
		return remember_legacy_type(registry, item);
	if (!strchr(name, '.') || !sp_type_name(name) ||
		sp_registry_type(registry, name))
		return true;
	if (registry->legacy_count == SP_COUNT(registry->legacy_types))
		return false;
	strcpy(registry->legacy_types[registry->legacy_count++], name);
	return true;
}

static sp_status add_legacy_action(void *context, const sp_action *action)
{
	if (add_action(context, action) != SP_OK)
		return SP_ERROR;
	auto *transaction = static_cast<registration *>(context);
	sp_registry *registry = transaction->registry;
	bool ok = true;
	for (size_t i = 0; i < action->input_count && ok; ++i)
		ok = remember_legacy_type(registry, action->inputs[i].type);
	for (size_t i = 0; i < action->output_count && ok; ++i)
		ok = remember_legacy_type(registry, action->outputs[i].type);
	for (size_t i = 0; i < action->setting_count && ok; ++i)
		ok = remember_legacy_type(registry, action->settings[i].type);
	transaction->failed = !ok;
	return ok ? SP_OK : SP_ERROR;
}

static sp_host_v4 host_v4(registration *transaction)
{
	return {SP_ABI_V4, transaction, add_action, add_type, add_producer,
		add_action_memory, add_type_memory};
}

static void builtin_memory(sp_registry *registry)
{
	for (size_t i = 0; i < registry->count; ++i) {
		if (registry->has_action_memory[i])
			continue;
		const sp_action *action = registry->actions[i];
		const char *name = action->name;
		sp_action_memory memory = {};
		/* Settings fit in a flow document. A file read may stage a
		 * full value. A decoder may cache its registry between events.
		 */
		if (action->prepare)
			memory.persistent_bytes = SP_VALUE_MAX_BYTES + 4096u;
		if (!strcmp(name, "core.cast") || !strcmp(name, "array.make"))
			memory.persistent_bytes = 256u;
		if (!strcmp(name, "file.read")) {
			memory.persistent_bytes += SP_VALUE_MAX_BYTES + 4096u;
			memory.scratch_bytes = SP_VALUE_MAX_BYTES + 4096u;
		} else if (!strcmp(name, "file.write") ||
			!strcmp(name, "vmf.decode-pdu") ||
			!strcmp(name, "vmf.decode") ||
			!strcmp(name, "vmf.report")) {
			memory.scratch_bytes = SP_VALUE_MAX_BYTES + 4096u;
		} else if (!strncmp(name, "vmf.fields.", 11)) {
			memory.scratch_bytes = SP_VALUE_MAX_BYTES + 4096u;
		} else if (!strncmp(name, "vmf.encode-", 11)) {
			memory.scratch_bytes = SP_VALUE_MAX_BYTES + 4096u;
		}
		registry->action_memory[i] = memory;
		registry->has_action_memory[i] = true;
	}
	for (size_t i = 0; i < registry->type_count; ++i) {
		if (registry->has_type_memory[i])
			continue;
		const char *name = registry->types[i]->name;
		size_t size = 0;
		if (!strcmp(name, "json"))
			size = 3 * sizeof(void *);
		else if (!strcmp(name, "xml") || !strcmp(name, "payload"))
			size = SP_VALUE_MAX_BYTES + 4096u;
		else if (!strcmp(name, "field") || !strcmp(name, "vmf.control"))
			size = 256u;
		else if (!strcmp(name, "vmf.header"))
			size = 4096u;
		registry->type_memory[i] = {size, size ? alignof(void *) : 1u};
		registry->has_type_memory[i] = true;
	}
}

sp_status sp_registry_init(
	sp_registry *registry, bool json, sp_diagnostic *diag)
{
	*registry = {};
	registration transaction = {registry, 0, 0, false};
	const sp_host_v3 host = {SP_ABI_V3, &transaction, add_action, add_type};
	const sp_host_v4 bounded = host_v4(&transaction);
	if (sp_json_register_type(&host) != SP_OK ||
		sp_builtin_register(&host) != SP_OK ||
		sp_io_register(&bounded) != SP_OK ||
		sp_tak_register(&bounded) != SP_OK ||
		sp_xml_register(&host) != SP_OK ||
		sp_vmf_register(&host) != SP_OK ||
		(json && sp_json_register_v4(&bounded) != SP_OK) ||
		transaction.failed) {
		*registry = {};
		return sp_fail(diag, "static registration failed");
	}
	builtin_memory(registry);
	return SP_OK;
}

static sp_status register_module(sp_registry *registry, sp_register_fn_v4 v4,
	sp_register_fn_v3 entry, sp_register_fn legacy)
{
	const size_t action_count = registry->count;
	const size_t type_count = registry->type_count;
	const size_t legacy_count = registry->legacy_count;
	registration transaction = {registry, action_count, type_count, false};
	sp_status result;
	if (v4) {
		const sp_host_v4 host = host_v4(&transaction);
		result = v4(&host);
	} else if (entry) {
		const sp_host_v3 host = {SP_ABI_V3, &transaction, add_action,
			add_type};
		result = entry(&host);
	} else {
		const sp_host_v2 host = {
			SP_ABI_V2, &transaction, add_legacy_action};
		result = legacy(&host);
	}
	bool changed = action_count != registry->count ||
		type_count != registry->type_count;
	if (result != SP_OK || transaction.failed || !changed) {
		registry->count = action_count;
		registry->type_count = type_count;
		registry->legacy_count = legacy_count;
		return SP_ERROR;
	}
	return SP_OK;
}

sp_status sp_registry_register(sp_registry *registry, sp_register_fn_v3 entry,
	sp_diagnostic *diag)
{
	if (!entry ||
		register_module(registry, nullptr, entry, nullptr) != SP_OK)
		return sp_fail(diag, "static module registration failed");
	return SP_OK;
}

sp_status sp_registry_register_v4(
	sp_registry *registry, sp_register_fn_v4 entry, sp_diagnostic *diag)
{
	if (!entry ||
		register_module(registry, entry, nullptr, nullptr) != SP_OK)
		return sp_fail(diag, "static module registration failed");
	return SP_OK;
}

sp_status sp_registry_load(
	sp_registry *registry, const char *path, sp_diagnostic *diag)
{
	if (registry->module_count == SP_COUNT(registry->modules))
		return sp_fail(diag, "too many shared modules");
	void *module = dlopen(path, RTLD_LOCAL | RTLD_NOW);
	if (!module)
		return sp_fail(diag, "%s", dlerror());
	auto v4 = reinterpret_cast<sp_register_fn_v4>(
		dlsym(module, SP_MODULE_ENTRY_V4));
	auto entry = v4 ? nullptr : reinterpret_cast<sp_register_fn_v3>(
		dlsym(module, SP_MODULE_ENTRY_V3));
	auto legacy = v4 || entry ? nullptr : reinterpret_cast<sp_register_fn>(
		dlsym(module, SP_MODULE_ENTRY_V2));
	if (!v4 && !entry && !legacy) {
		dlclose(module);
		return sp_fail(diag, "module %s needs %s, %s, or %s", path,
			SP_MODULE_ENTRY_V4, SP_MODULE_ENTRY_V3,
			SP_MODULE_ENTRY_V2);
	}
	if (register_module(registry, v4, entry, legacy) != SP_OK) {
		dlclose(module);
		return sp_fail(diag, "registration failed for %s", path);
	}
	registry->modules[registry->module_count++] = module;
	return SP_OK;
}

void sp_registry_destroy(sp_registry *registry)
{
	while (registry->module_count)
		dlclose(registry->modules[--registry->module_count]);
	registry->count = 0;
	registry->type_count = 0;
	registry->legacy_count = 0;
}

static void catalog_ports(yyjson_mut_doc *doc, yyjson_mut_val *array,
	const sp_port *ports, size_t count)
{
	for (size_t i = 0; i < count; ++i) {
		const sp_port *port = ports + i;
		yyjson_mut_val *obj = yyjson_mut_obj(doc);
		yyjson_mut_arr_append(array, obj);
		yyjson_mut_obj_add_str(doc, obj, "name", port->name);
		yyjson_mut_obj_add_str(doc, obj, "type", port->type);
		yyjson_mut_obj_add_bool(
			doc, obj, "optional", port->flags & SP_OPTIONAL);
		yyjson_mut_obj_add_bool(
			doc, obj, "indexed", port->flags & SP_INDEXED);
	}
}

char *sp_catalog(const sp_registry *registry)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return nullptr;
	yyjson_mut_val *array = yyjson_mut_arr(doc);
	yyjson_mut_doc_set_root(doc, array);
	for (size_t i = 0; i < registry->count; ++i) {
		const sp_action *action = registry->actions[i];
		yyjson_mut_val *obj = yyjson_mut_obj(doc);
		yyjson_mut_arr_append(array, obj);
		yyjson_mut_obj_add_str(doc, obj, "name", action->name);
		yyjson_mut_obj_add_str(doc, obj, "label", action->label);
		yyjson_mut_obj_add_bool(
			doc, obj, "source", action->flags & SP_SOURCE);
		yyjson_mut_obj_add_bool(doc, obj, "producer",
			registry->producers[i] || (action->flags & SP_SOURCE));
		yyjson_mut_obj_add_bool(
			doc, obj, "startup", action->flags & SP_STARTUP);
		yyjson_mut_obj_add_bool(
			doc, obj, "callable", sp_callable(action));
		catalog_ports(doc, yyjson_mut_obj_add_arr(doc, obj, "inputs"),
			action->inputs, action->input_count);
		catalog_ports(doc, yyjson_mut_obj_add_arr(doc, obj, "outputs"),
			action->outputs, action->output_count);
		yyjson_mut_val *settings =
			yyjson_mut_obj_add_arr(doc, obj, "settings");
		for (size_t j = 0; j < action->setting_count; ++j) {
			const sp_setting *setting = action->settings + j;
			yyjson_mut_val *item = yyjson_mut_obj(doc);
			yyjson_mut_arr_append(settings, item);
			yyjson_mut_obj_add_str(
				doc, item, "name", setting->name);
			yyjson_mut_obj_add_str(
				doc, item, "type", setting->type);
			yyjson_mut_obj_add_bool(
				doc, item, "required", setting->required);
		}
	}
	char *text = yyjson_mut_write(doc, 0, nullptr);
	yyjson_mut_doc_free(doc);
	return text;
}

static bool catalog_type(yyjson_mut_doc *doc, yyjson_mut_val *array,
	const char *name, const char *literal)
{
	yyjson_mut_val *item = yyjson_mut_obj(doc);
	return item && yyjson_mut_arr_append(array, item) &&
	       yyjson_mut_obj_add_str(doc, item, "name", name) &&
	       yyjson_mut_obj_add_str(doc, item, "literal", literal);
}

char *sp_types_catalog(const sp_registry *registry)
{
	static const char *const forms[] = {"none", "json", "text"};
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return nullptr;
	yyjson_mut_val *array = yyjson_mut_arr(doc);
	yyjson_mut_doc_set_root(doc, array);
	bool ok = array != nullptr;
	for (size_t i = 0; i < registry->type_count && ok; ++i) {
		const sp_type_descriptor *type = registry->types[i];
		ok = catalog_type(doc, array, type->name,
			forms[type->literal_form]);
	}
	for (size_t i = 0; i < registry->legacy_count && ok; ++i)
		ok = catalog_type(doc, array, registry->legacy_types[i],
			"none");
	char *text = ok ? yyjson_mut_write(doc, 0, nullptr) : nullptr;
	yyjson_mut_doc_free(doc);
	return text;
}
