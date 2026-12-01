#include "internal.h"

#include <stream_pipeline/json_plugin.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool sp_callable(const sp_action *action)
{
	return !(action->flags & SP_SOURCE) && !action->open &&
	       action->output_count;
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

static sp_status add_action(void *context, const sp_action *action)
{
	auto *registry = static_cast<sp_registry *>(context);
	if (!action || !action->name || !*action->name || !action->label ||
		!action->invoke ||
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
	registry->actions[registry->count++] = action;
	return SP_OK;
}

sp_status sp_registry_init(
	sp_registry *registry, bool json, sp_diagnostic *diag)
{
	*registry = {};
	const sp_host_v2 host = {SP_ABI_V2, registry, add_action};
	if (sp_builtin_register(&host) != SP_OK ||
		sp_io_register(&host) != SP_OK ||
		sp_xml_register(&host) != SP_OK ||
		sp_vmf_register(&host) != SP_OK ||
		(json && sp_json_register_v2(&host) != SP_OK))
		return sp_fail(diag, "static registration failed");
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
	const sp_host_v2 host = {SP_ABI_V2, registry, add_action};
	auto entry = reinterpret_cast<sp_register_fn>(
		dlsym(module, SP_MODULE_ENTRY_V2));
	if (!entry) {
		dlclose(module);
		return sp_fail(
			diag, "module %s needs %s", path, SP_MODULE_ENTRY_V2);
	}
	size_t first = registry->count;
	if (entry(&host) != SP_OK || first == registry->count) {
		registry->count = first;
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
