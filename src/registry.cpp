#include "port_signature.h"
#include "internal.h"
#include "io_plugin.h"
#include "json_value.h"
#include "memory.h"
#include "plugins/lattice_events/lattice_plugin.h"
#include "plugins/vmf/vmf_plugin.h"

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

sp_plan_memory sp_registry_memory_plan(
	const sp_registry *registry, const sp_action *action)
{
	size_t i = action_index(registry, action);
	return i < registry->count ? registry->memory_plans[i] : nullptr;
}

const sp_allocation_class *sp_registry_allocation_classes(
	const sp_registry *registry, const sp_action *action, size_t *count)
{
	size_t i = action_index(registry, action);
	*count = i < registry->count ? registry->allocation_class_count[i] : 0;
	return *count ? registry->allocation_classes[i] : nullptr;
}

bool sp_registry_class_outputs(const sp_registry *registry,
	const sp_action *action)
{
	size_t i = action_index(registry, action);
	return i < registry->count && registry->class_outputs[i];
}

bool sp_registry_class_allocations(const sp_registry *registry,
	const sp_action *action)
{
	size_t i = action_index(registry, action);
	return i < registry->count && registry->class_allocations[i];
}

unsigned sp_registry_action_abi(
	const sp_registry *registry, const sp_action *action)
{
	size_t i = action_index(registry, action);
	return i < registry->count ? registry->action_abi[i] : 0;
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
	if (!name || strlen(name) > SP_TYPE_EXPRESSION_MAX_BYTES)
		return false;
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t count = sp_composite_arity(name);
	if (count) {
		for (size_t i = 0; i < count; ++i)
			if (!sp_composite_member(name, i, item, sizeof(item)) ||
			    !sp_registry_type(registry, item))
				return false;
		return true;
	}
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
	return type && (valid_signature(type) || !strcmp(type, "$type") ||
			       !strcmp(type, "$type[]") ||
			       !strcmp(type, "optional<$type>") ||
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
			(!input && (port->flags & SP_INDEXED)))
			return false;
		for (size_t j = 0; j < i; ++j)
			if (!strcmp(port->name, ports[j].name))
				return false;
	}
	return true;
}

static uint32_t signature_parameters(const sp_port *ports, size_t count)
{
	uint32_t parameters = 0;
	for (size_t i = 0; i < count; ++i)
		for (const char *p = ports[i].type; *p; ++p)
			if (*p == '$' && p[1] >= 'A' && p[1] <= 'Z')
				parameters |= UINT32_C(1) << (p[1] - 'A');
	return parameters;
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
	if (signature_parameters(action->outputs, action->output_count) &
	    ~signature_parameters(action->inputs, action->input_count))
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
	registry->memory_plans[index] = nullptr;
	registry->allocation_classes[index] = nullptr;
	registry->allocation_class_count[index] = 0;
	registry->class_outputs[index] = false;
	registry->class_allocations[index] = false;
	registry->action_abi[index] = SP_ABI_V3;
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

static sp_status add_memory_plan(void *context, const sp_action *action,
	sp_plan_memory plan)
{
	auto *transaction = static_cast<registration *>(context);
	sp_registry *registry = transaction->registry;
	size_t i = action_index(registry, action);
	if (transaction->failed || !plan || i == registry->count ||
		i < transaction->first_action || registry->memory_plans[i]) {
		transaction->failed = true;
		return SP_ERROR;
	}
	registry->memory_plans[i] = plan;
	return SP_OK;
}

static sp_status add_allocation_classes(void *context, const sp_action *action,
	const sp_allocation_class *classes, size_t count)
{
	auto *transaction = static_cast<registration *>(context);
	sp_registry *registry = transaction->registry;
	size_t i = action_index(registry, action);
	if (transaction->failed || !classes || !count ||
		count > SP_ALLOCATION_CLASS_LIMIT || i == registry->count ||
		i < transaction->first_action ||
		registry->allocation_class_count[i]) {
		transaction->failed = true;
		return SP_ERROR;
	}
	for (size_t j = 0; j < count; ++j) {
		if (!classes[j].size || (!classes[j].persistent_count &&
			!classes[j].per_event_count)) {
			transaction->failed = true;
			return SP_ERROR;
		}
	}
	registry->allocation_classes[i] = classes;
	registry->allocation_class_count[i] = count;
	return SP_OK;
}

static sp_status require_class_outputs(void *context, const sp_action *action)
{
	auto *transaction = static_cast<registration *>(context);
	sp_registry *registry = transaction->registry;
	size_t i = action_index(registry, action);
	if (transaction->failed || i == registry->count ||
		i < transaction->first_action || registry->class_outputs[i]) {
		transaction->failed = true;
		return SP_ERROR;
	}
	registry->class_outputs[i] = true;
	return SP_OK;
}

static sp_status require_class_allocations(void *context,
	const sp_action *action)
{
	auto *transaction = static_cast<registration *>(context);
	sp_registry *registry = transaction->registry;
	size_t i = action_index(registry, action);
	if (transaction->failed || i == registry->count ||
	    i < transaction->first_action || registry->class_allocations[i]) {
		transaction->failed = true;
		return SP_ERROR;
	}
	registry->class_allocations[i] = true;
	return SP_OK;
}

static sp_status add_backing_destructor(void *context, void (*destroy)(void *))
{
	auto *transaction = static_cast<registration *>(context);
	sp_registry *registry = transaction->registry;
	if (transaction->failed || !destroy) {
		transaction->failed = true;
		return SP_ERROR;
	}
	for (size_t i = 0; i < registry->backing_lease_count; ++i)
		if (sp_backing_lease_matches(registry->backing_leases[i],
		                             destroy))
			return SP_OK;
	if (registry->backing_lease_count ==
	    SP_COUNT(registry->backing_leases)) {
		transaction->failed = true;
		return SP_ERROR;
	}
	sp_backing_lease *lease = sp_backing_lease_create(destroy);
	if (!lease) {
		transaction->failed = true;
		return SP_ERROR;
	}
	registry->backing_leases[registry->backing_lease_count++] = lease;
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

static bool subcard_id_valid(const char *id)
{
	if (!id || *id < 'a' || *id > 'z' || strlen(id) > 63)
		return false;
	for (const char *ch = id + 1; *ch; ++ch)
		if ((*ch < 'a' || *ch > 'z') && (*ch < '0' || *ch > '9') &&
			*ch != '_' && *ch != '-')
			return false;
	return true;
}

static bool has_name(const char *const *names, size_t count, const char *name)
{
	for (size_t i = 0; i < count; ++i)
		if (!strcmp(names[i], name))
			return true;
	return false;
}

static bool subcard_names_valid(const sp_action *action,
	const char *const *names, size_t count, bool input)
{
	size_t declared = input ? action->input_count : action->setting_count;
	if (count > declared || (count && !names))
		return false;
	for (size_t i = 0; i < count; ++i) {
		if (!names[i] || has_name(names, i, names[i]))
			return false;
		size_t j = 0;
		for (; j < declared; ++j) {
			const char *name = input ? action->inputs[j].name :
				action->settings[j].name;
			if (!strcmp(name, names[i]))
				break;
		}
		if (j == declared)
			return false;
	}
	return true;
}

static bool names_overlap(const char *const *left, size_t left_count,
	const char *const *right, size_t right_count)
{
	for (size_t i = 0; i < left_count; ++i)
		if (has_name(right, right_count, left[i]))
			return true;
	return false;
}

static const char *const subcard_editors[] = {
	"form", "vmf-layout"
};

static bool subcard_editor_valid(const sp_subcard *subcard)
{
	switch (subcard->editor) {
	case SP_SUBCARD_FORM:
		return true;
	case SP_SUBCARD_VMF_LAYOUT:
		return !strcmp(subcard->action, "vmf.message");
	}
	return false;
}

static sp_status record_subcard(registration *transaction,
	const sp_subcard *subcard)
{
	sp_registry *registry = transaction->registry;
	if (!subcard || !subcard->action || !subcard_id_valid(subcard->id) ||
		!subcard->label || !*subcard->label ||
		!subcard_editor_valid(subcard) ||
		registry->subcard_count == SP_COUNT(registry->subcards))
		return SP_ERROR;
	const sp_action *action = nullptr;
	for (size_t i = transaction->first_action; i < registry->count; ++i) {
		if (!strcmp(registry->actions[i]->name, subcard->action)) {
			action = registry->actions[i];
			break;
		}
	}
	if (!action || !subcard_names_valid(action, subcard->settings,
			subcard->setting_count, false) ||
		!subcard_names_valid(action, subcard->inputs,
			subcard->input_count, true))
		return SP_ERROR;
	for (size_t i = 0; i < registry->subcard_count; ++i) {
		const sp_subcard *other = registry->subcards[i];
		if (strcmp(other->action, action->name))
			continue;
		if (!strcmp(other->id, subcard->id) ||
			names_overlap(other->settings, other->setting_count,
				subcard->settings, subcard->setting_count) ||
			names_overlap(other->inputs, other->input_count,
				subcard->inputs, subcard->input_count))
			return SP_ERROR;
	}
	registry->subcards[registry->subcard_count++] = subcard;
	return SP_OK;
}

static sp_status add_subcard(void *context, const sp_subcard *subcard)
{
	auto *transaction = static_cast<registration *>(context);
	if (transaction->failed)
		return SP_ERROR;
	sp_status status = record_subcard(transaction, subcard);
	transaction->failed = status != SP_OK;
	return status;
}

static sp_status register_subcards(registration *transaction,
	sp_register_subcards_fn_v1 entry)
{
	const sp_host_subcards_v1 host = {
		SP_SUBCARD_ABI_V1, transaction, add_subcard
	};
	return entry(&host);
}

static sp_host_v4 host_v4(registration *transaction)
{
	return {SP_ABI_V4, transaction, add_action, add_type, add_producer,
		add_action_memory, add_type_memory};
}

static sp_host_v5 host_v5(registration *transaction)
{
	return {SP_ABI_V5, transaction, add_action, add_type, add_producer,
		add_action_memory, add_type_memory, add_memory_plan,
		add_allocation_classes, require_class_outputs,
		add_backing_destructor, require_class_allocations};
}

static void builtin_memory(sp_registry *registry)
{
	for (size_t i = 0; i < registry->count; ++i) {
		if (registry->has_action_memory[i] || registry->memory_plans[i])
			continue;
		const sp_action *action = registry->actions[i];
		const char *name = action->name;
		sp_action_memory memory = {};
		/* Legacy preparation still needs a conservative allowance. */
		if (action->prepare)
			memory.persistent_bytes = SP_VALUE_MAX_BYTES + 4096u;
		if (!strcmp(name, "core.cast") || !strcmp(name, "array.make"))
			memory.persistent_bytes = 256u;
		registry->action_memory[i] = memory;
		registry->has_action_memory[i] = true;
		if (!strcmp(name, "core.cast")) {
			registry->memory_plans[i] = sp_builtin_cast_plan;
			registry->allocation_classes[i] =
			        sp_builtin_cast_class();
			registry->allocation_class_count[i] = 2;
			registry->class_outputs[i] = true;
			registry->class_allocations[i] = true;
		}
	}
	for (size_t i = 0; i < registry->type_count; ++i) {
		if (registry->has_type_memory[i])
			continue;
		registry->type_memory[i] = {0, 1};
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
	const sp_host_v5 planned = host_v5(&transaction);
	if (sp_json_register_type_v4(&bounded) != SP_OK ||
		sp_json_register_backing(&planned) != SP_OK ||
		sp_builtin_register(&host) != SP_OK ||
		sp_register_comment(&planned) != SP_OK ||
		sp_register_timer(&planned) != SP_OK ||
		sp_register_arithmetic(&planned) != SP_OK ||
		sp_register_utc(&planned) != SP_OK ||
		sp_register_burtle(&planned) != SP_OK ||
		sp_register_new_core(&planned) != SP_OK ||
		sp_register_array_each(&planned) != SP_OK ||
		sp_register_wire(&planned) != SP_OK ||
		sp_io_register(&planned) != SP_OK ||
		(json && sp_json_register_v5(&planned) != SP_OK) ||
		transaction.failed) {
		sp_registry_destroy(registry);
		*registry = {};
		return sp_fail(diag, "static registration failed");
	}
	builtin_memory(registry);
	for (size_t i = 0; i < registry->count; ++i)
		if (registry->memory_plans[i])
			registry->action_abi[i] = SP_ABI_V5;
	return SP_OK;
}

static sp_status register_module(sp_registry *registry, sp_register_fn_v5 v5,
	sp_register_fn_v4 v4,
	sp_register_fn_v3 entry, sp_register_fn legacy,
	sp_register_subcards_fn_v1 subcards)
{
	const size_t action_count = registry->count;
	const size_t type_count = registry->type_count;
	const size_t legacy_count = registry->legacy_count;
	const size_t backing_lease_count = registry->backing_lease_count;
	const size_t subcard_count = registry->subcard_count;
	registration transaction = {registry, action_count, type_count, false};
	sp_status result;
	if (v5) {
		const sp_host_v5 host = host_v5(&transaction);
		result = v5(&host);
	} else if (v4) {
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
	if (v5 && result == SP_OK && !transaction.failed) {
		for (size_t i = action_count; i < registry->count; ++i)
			if ((!registry->has_action_memory[i] &&
				!registry->memory_plans[i]) ||
				(registry->allocation_class_count[i] &&
				 !registry->memory_plans[i]) ||
				(registry->class_outputs[i] &&
				 !registry->allocation_class_count[i]))
				transaction.failed = true;
		for (size_t i = type_count; i < registry->type_count; ++i)
			if (!registry->has_type_memory[i])
				transaction.failed = true;
	}
	if (result == SP_OK && !transaction.failed && subcards)
		result = register_subcards(&transaction, subcards);
	if (result != SP_OK || transaction.failed || !changed) {
		while (registry->backing_lease_count > backing_lease_count)
			sp_backing_lease_release(registry->backing_leases[
				--registry->backing_lease_count]);
		registry->count = action_count;
		registry->type_count = type_count;
		registry->legacy_count = legacy_count;
		registry->subcard_count = subcard_count;
		return SP_ERROR;
	}
	unsigned abi = v5 ? SP_ABI_V5 : v4 ? SP_ABI_V4 :
		entry ? SP_ABI_V3 : SP_ABI_V2;
	for (size_t i = action_count; i < registry->count; ++i)
		registry->action_abi[i] = abi;
	return SP_OK;
}

sp_status sp_registry_register(sp_registry *registry, sp_register_fn_v3 entry,
	sp_diagnostic *diag)
{
	if (!entry || register_module(registry, nullptr, nullptr, entry,
			nullptr, nullptr) != SP_OK)
		return sp_fail(diag, "static module registration failed");
	return SP_OK;
}

sp_status sp_registry_register_v4(
	sp_registry *registry, sp_register_fn_v4 entry, sp_diagnostic *diag)
{
	if (!entry || register_module(registry, nullptr, entry, nullptr,
			nullptr, nullptr) != SP_OK)
		return sp_fail(diag, "static module registration failed");
	return SP_OK;
}

sp_status sp_registry_register_v5(
	sp_registry *registry, sp_register_fn_v5 entry, sp_diagnostic *diag)
{
	return sp_registry_register_v5_with_subcards(registry, entry, nullptr,
		diag);
}

sp_status sp_registry_register_v5_with_subcards(sp_registry *registry,
	sp_register_fn_v5 entry, sp_register_subcards_fn_v1 subcards,
	sp_diagnostic *diag)
{
	if (!entry || register_module(registry, entry, nullptr, nullptr,
			nullptr, subcards) != SP_OK)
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
	auto v5 = reinterpret_cast<sp_register_fn_v5>(
		dlsym(module, SP_MODULE_ENTRY_V5));
	auto v4 = v5 ? nullptr : reinterpret_cast<sp_register_fn_v4>(
		dlsym(module, SP_MODULE_ENTRY_V4));
	auto entry = v5 || v4 ? nullptr : reinterpret_cast<sp_register_fn_v3>(
		dlsym(module, SP_MODULE_ENTRY_V3));
	auto legacy = v5 || v4 || entry
	                      ? nullptr
	                      : reinterpret_cast<sp_register_fn>(
	                                dlsym(module, SP_MODULE_ENTRY_V2));
	if (!v5 && !v4 && !entry && !legacy) {
		dlclose(module);
		return sp_fail(diag, "module %s needs %s, %s, %s, or %s", path,
		               SP_MODULE_ENTRY_V5, SP_MODULE_ENTRY_V4,
		               SP_MODULE_ENTRY_V3, SP_MODULE_ENTRY_V2);
	}
	auto subcards = reinterpret_cast<sp_register_subcards_fn_v1>(
		dlsym(module, SP_SUBCARD_MODULE_ENTRY_V1));
	auto *lattice = static_cast<const sp_lattice_compiler *>(
		dlsym(module, SP_LATTICE_COMPILER_ENTRY));
	auto *vmf = static_cast<const sp_vmf_compiler *>(
		dlsym(module, SP_VMF_COMPILER_ENTRY));
	if ((lattice && (registry->lattice || !v5)) ||
	    (vmf && (registry->vmf || !v5 || !subcards)) ||
	    register_module(registry, v5, v4, entry, legacy, subcards) !=
		    SP_OK) {
		dlclose(module);
		return sp_fail(diag, "registration failed for %s", path);
	}
	if (lattice)
		registry->lattice = lattice;
	if (vmf)
		registry->vmf = vmf;
	registry->modules[registry->module_count++] = module;
	return SP_OK;
}

void sp_registry_destroy(sp_registry *registry)
{
	while (registry->backing_lease_count)
		sp_backing_lease_release(registry->backing_leases[
			--registry->backing_lease_count]);
	registry->lattice = nullptr;
	registry->vmf = nullptr;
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

static bool catalog_names(yyjson_mut_doc *doc, yyjson_mut_val *obj,
	const char *key, const char *const *names, size_t count)
{
	yyjson_mut_val *array = yyjson_mut_obj_add_arr(doc, obj, key);
	if (!array)
		return false;
	for (size_t i = 0; i < count; ++i)
		if (!yyjson_mut_arr_add_str(doc, array, names[i]))
			return false;
	return true;
}

static bool catalog_subcards(const sp_registry *registry, yyjson_mut_doc *doc,
	yyjson_mut_val *obj, const sp_action *action)
{
	yyjson_mut_val *array = nullptr;
	for (size_t i = 0; i < registry->subcard_count; ++i) {
		const sp_subcard *subcard = registry->subcards[i];
		if (strcmp(subcard->action, action->name))
			continue;
		if (!array)
			array = yyjson_mut_obj_add_arr(doc, obj, "subcards");
		yyjson_mut_val *item = yyjson_mut_obj(doc);
		if (!array || !item || !yyjson_mut_arr_append(array, item) ||
			!yyjson_mut_obj_add_str(doc, item, "id", subcard->id) ||
			!yyjson_mut_obj_add_str(doc, item, "label",
				subcard->label) ||
			!yyjson_mut_obj_add_str(doc, item, "editor",
				subcard_editors[subcard->editor]) ||
			!catalog_names(doc, item, "settings", subcard->settings,
				subcard->setting_count) ||
			!catalog_names(doc, item, "inputs", subcard->inputs,
				subcard->input_count))
			return false;
	}
	return true;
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
		if (registry->vmf && registry->vmf->internal_action(action))
			continue;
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
		yyjson_mut_obj_add_bool(doc, obj, "callable",
			sp_callable(action) || !strcmp(action->name, "core.comment"));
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
		if (!catalog_subcards(registry, doc, obj, action)) {
			yyjson_mut_doc_free(doc);
			return nullptr;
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
