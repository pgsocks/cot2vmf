#include "port_signature.h"
#include "memory.h"
#include "buffer_plan.h"
#include "json_value.h"
#include "record.h"
#include "plugins/lattice_events/lattice_plugin.h"
#include "plugins/vmf/vmf_plugin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct result {
	const sp_value *value;
	const sp_diagnostic *diagnostic;
};

struct call_frame {
	result args[SP_PORT_LIMIT];
	sp_diagnostic errors[SP_PORT_LIMIT];
	result vars[SP_VARIABLE_LIMIT];
	const sp_value *aliases[SP_VARIABLE_LIMIT];
	bool consumed[SP_PORT_LIMIT];
};

struct path_bound {
	path_bound *next;
	sp_value_bound bound;
	size_t port;
	bool buffered;
	bool absent;
	char path[1];
};

struct path_use {
	path_use *next;
	size_t port;
	size_t until;
	char path[1];
};

struct node;
struct producer_context;

struct queued_event {
	const sp_value *values[SP_PORT_LIMIT];
	sp_diagnostic error;
	uint64_t permit;
	size_t next;
	size_t reserved_next;
	bool failed;
};

struct binding {
	node *producer;
	const result *upstream;
	result literal;
	size_t variable; /* One-based reference to a clause variable. */
	sp_argument_mode mode;
	const char *type;
	bool lift;
	bool unwrap;
	bool may_be_absent;
};

enum card_kind { NATIVE_CARD, CALL_CARD, MAKE_RECORD_CARD, GET_RECORD_CARD };
enum graph_state {
	GRAPH_COMPILED,
	GRAPH_OPEN,
	GRAPH_END,
	GRAPH_CANCELLED,
	GRAPH_FAILED
};

struct node {
	const sp_action *action;
	const sp_producer *producer;
	producer_context *production;
	const node *domain;
	sp_action generated;
	sp_port *generated_inputs;
	sp_port generated_output;
	card_kind kind;
	sp_call_mode call_mode;
	bool unwrap_call_argument;
	const sp_pipeline *target;
	const sp_record *record;
	size_t field;
	const char *id;
	const char *label;
	yyjson_val *settings;
	yyjson_val *inputs;
	node *lattice_mapping;
	node *lattice_owner;
	node *vmf_schema;
	node *vmf_owner;
	const char *lattice_output;
	size_t lattice_mapping_count;
	size_t vmf_mapping_count;
	yyjson_doc *owned_settings;
	char *owned_id;
	binding in[SP_PORT_LIMIT];
	result out[SP_PORT_LIMIT];
	const node *last_consumer[SP_PORT_LIMIT];
	bool terminal_output[SP_PORT_LIMIT];
	sp_value_bound output_bounds[SP_PORT_LIMIT];
	uint64_t buffered_outputs;
	sp_class_lifetimes lifetimes;
	sp_member_forward *forwards;
	path_bound *member_bounds;
	path_use *member_uses;
	size_t live_until[SP_PORT_LIMIT];
	uint64_t forwarded_outputs;
	uint64_t absent_outputs;
	size_t order_index;
	uint64_t escaping_outputs;
	bool inline_output[SP_PORT_LIMIT];
	size_t inline_size[SP_PORT_LIMIT];
	sp_action_memory planned_memory;
	sp_vmf_encoder_plan vmf_encoder;
	size_t class_sizes[SP_ALLOCATION_CLASS_LIMIT];
	sp_allocation_class builtin_classes[2];
	sp_memory_account *account;
	size_t account_index;
	size_t account_limit;
	const char *types[SP_PORT_LIMIT];
	const char *raw_types[SP_PORT_LIMIT];
	const char *input_signatures[SP_PORT_LIMIT];
	size_t input_count;
	void *state;
	bool resolved;
	bool ordered;
	bool active;
	bool event_dependent;
	bool pipeline_owned_outputs;
	bool class_outputs;
	bool disabled_plan;
	bool planned_array;
	bool planned_record;
	bool planned_length;
	bool exhausted;
	bool needed;
	bool failed;
	bool failure_used;
	sp_diagnostic error;
};

struct producer_context {
	node *card;
	producer_context *parent;
	producer_context *sibling;
	producer_context *children;
	producer_context *last_child;
	const sp_value *inputs[SP_PORT_LIMIT];
	uint64_t parent_event;
	size_t head;
	size_t tail;
	bool started;
	bool complete;
};

struct sp_graph {
	const sp_registry *registry;
	yyjson_doc *document;
	sp_project *project;
	const sp_pipeline *definition;
	const sp_clause *clause;
	const char *name;
	size_t clause_number;
	binding *terminal;
	size_t terminal_count;
	node *nodes;
	node **order;
	call_frame *call_frames;
	sp_memory_account *lift_account;
	sp_memory_account *framework_account;
	size_t count;
	size_t visible_count;
	node **sources;
	size_t source_count;
	size_t source_cursor;
	queued_event *events;
	size_t event_capacity;
	sp_memory_pool *memory;
	size_t memory_bytes;
	size_t buffer_capacity;
	size_t free_event;
	producer_context *producers;
	size_t producer_count;
	producer_context *active_producer;
	uint64_t event_id;
	graph_state state;
	sp_diagnostic critical;
	bool pumping;
};

static void clear_result(result *slot)
{
	sp_value_release(slot->value);
	*slot = {};
}

static void clear_outputs(node *card)
{
	for (size_t i = 0; i < card->action->output_count; ++i)
		clear_result(card->out + i);
	card->failed = false;
	card->failure_used = false;
}

static void clear_production(sp_graph *graph);

static void free_member_plan(node *card)
{
	while (card->forwards) {
		auto *next = card->forwards->next;
		free(card->forwards);
		card->forwards = next;
	}
	while (card->member_bounds) {
		auto *next = card->member_bounds->next;
		free(card->member_bounds);
		card->member_bounds = next;
	}
	while (card->member_uses) {
		auto *next = card->member_uses->next;
		free(card->member_uses);
		card->member_uses = next;
	}
}

void sp_graph_destroy(sp_graph *graph)
{
	if (!graph)
		return;
	sp_memory_pool *memory = graph->memory;
	sp_memory_pool *previous = nullptr;
	if (memory)
		previous = sp_memory_use(memory);
	clear_production(graph);
	if (graph->document && graph->project) {
		for (size_t i = 0; i < graph->project->pipeline_count; ++i) {
			sp_pipeline *def = graph->project->pipelines + i;
			for (size_t j = 0; j < def->clause_count; ++j)
				sp_graph_destroy(def->clauses[j].graph);
		}
	}
	for (size_t i = graph->count; i > 0; --i) {
		node *card = graph->order && graph->order[i - 1]
				     ? graph->order[i - 1]
				     : nullptr;
		if (card && card->action->destroy && card->state) {
			sp_memory_account *previous_account =
				sp_memory_use_account(card->account);
			card->action->destroy(card->state);
			sp_memory_use_account(previous_account);
		}
	}
	for (size_t i = 0; graph->nodes && i < graph->count; ++i) {
		node *card = graph->nodes + i;
		if (card->action)
			clear_outputs(card);
		for (size_t j = 0; j < SP_PORT_LIMIT; ++j) {
			sp_type_release(card->types[j]);
			sp_type_release(card->raw_types[j]);
			sp_type_release(card->input_signatures[j]);
			sp_type_release(card->in[j].type);
			clear_result(&card->in[j].literal);
		}
		free_member_plan(card);
		free(card->generated_inputs);
		yyjson_doc_free(card->owned_settings);
		free(card->owned_id);
	}
	for (size_t j = 0; graph->terminal && j < graph->terminal_count; ++j) {
		clear_result(&graph->terminal[j].literal);
		sp_type_release(graph->terminal[j].type);
	}
	free(graph->terminal);
	if (graph->document)
		sp_project_destroy(graph->project);
	yyjson_doc_free(graph->document);
	sp_deallocate(graph->call_frames);
	sp_deallocate(graph->sources);
	sp_deallocate(graph->events);
	sp_deallocate(graph->producers);
	free(graph->nodes);
	free(graph->order);
	free(graph);
	if (memory) {
		sp_memory_use(previous);
		sp_memory_pool_release(memory);
	}
	if (!sp_memory_has_current())
		sp_backing_leases_drain();
}

static bool set_type(const char **slot, const char *type)
{
	const char *interned = sp_type_intern(type);
	if (!interned)
		return false;
	sp_type_release(*slot);
	*slot = interned;
	return true;
}

static bool resolve_type(const sp_graph *graph, const node *card,
	const char *type, char *out, size_t capacity)
{
	const char *parameter = strstr(type, "$type");
	int written;
	if (parameter) {
		const char *selected =
			sp_string(yyjson_obj_get(card->settings, "type"));
		if (!(graph->project && graph->project->fixed_lists ?
		      sp_fixed_type(selected) : sp_type(selected)))
			return false;
		written = snprintf(out, capacity, "%.*s%s%s",
			int(parameter - type), type, selected, parameter + 5);
	} else
		written = snprintf(out, capacity, "%s", type);
	return written > 0 && static_cast<size_t>(written) < capacity;
}

static const sp_action *find_action(
	const sp_registry *registry, const char *name)
{
	if (!name)
		return nullptr;
	for (size_t i = 0; i < registry->count; ++i)
		if (!strcmp(name, registry->actions[i]->name))
			return registry->actions[i];
	return nullptr;
}

static node *find_node(sp_graph *graph, const char *id)
{
	if (!id)
		return nullptr;
	for (size_t i = 0; i < graph->visible_count && graph->nodes[i].id; ++i)
		if (!strcmp(graph->nodes[i].id, id))
			return graph->nodes + i;
	return nullptr;
}

static node *find_lattice_output(node *source, const char *output)
{
	for (size_t i = 0; i < source->lattice_mapping_count; ++i) {
		node *mapping = source->lattice_mapping + i;
		if (!strcmp(mapping->lattice_output, output))
			return mapping;
	}
	return nullptr;
}

static sp_status check_settings(
	const sp_registry *registry, node *card, sp_diagnostic *diag)
{
	size_t seen = 0;
	for (size_t i = 0; i < card->action->setting_count; ++i) {
		const sp_setting *setting = card->action->settings + i;
		if (!sp_registry_type(registry, setting->type))
			return sp_fail(diag, "%s: unknown setting type %s",
				card->id, setting->type);
		yyjson_val *value =
			yyjson_obj_get(card->settings, setting->name);
		if (!value && !setting->required)
			continue;
		if (!sp_literal(registry, setting->type, value))
			return sp_fail(diag,
				"%s: invalid or missing setting %s", card->id,
				setting->name);
		++seen;
	}
	if (seen != yyjson_obj_size(card->settings))
		return sp_fail(
			diag, "%s: unknown or duplicate setting", card->id);
	return SP_OK;
}

static bool valid_label(const char *label)
{
	if (!label || !*label || strlen(label) > SP_LABEL_LIMIT)
		return false;
	while (*label) {
		unsigned char byte = *label++;
		if (byte < ' ' || byte == 0x7f)
			return false;
	}
	return true;
}

static bool scope_type(const sp_graph *graph, const char *type)
{
	return graph->project ? sp_project_port_type(graph->project, type)
			      : sp_registry_type(graph->registry, type);
}

static bool binding_type(const sp_graph *graph, const char *expected,
	const char *actual)
{
	if (sp_matches(expected, actual))
		return true;
	if (!graph->project || !graph->project->fixed_lists)
		return false;
	char expected_item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	char actual_item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t arity = sp_composite_arity(expected);
	if (arity) {
		if (arity != sp_composite_arity(actual))
			return false;
		for (size_t i = 0; i < arity; ++i) {
			if (!sp_composite_member(expected, i, expected_item,
			    sizeof(expected_item)) ||
			    !sp_composite_member(actual, i, actual_item,
			    sizeof(actual_item)) ||
			    !binding_type(graph, expected_item, actual_item))
				return false;
		}
		return true;
	}
	size_t expected_length, actual_length;
	return sp_list_type(expected, expected_item, sizeof(expected_item),
		       &expected_length) &&
		sp_list_type(actual, actual_item, sizeof(actual_item),
			&actual_length) && actual_length != SP_LIST_DYNAMIC &&
		(expected_length == SP_LIST_DYNAMIC ||
			expected_length == SP_LIST_VARIABLE ||
			expected_length == actual_length) &&
		binding_type(graph, expected_item, actual_item);
}

static bool generated_ports(node *card, size_t count, const char *type)
{
	if (count) {
		card->generated_inputs =
			static_cast<sp_port *>(calloc(count, sizeof(sp_port)));
		if (!card->generated_inputs)
			return false;
	}
	card->generated_output = {"value", type, 0};
	card->generated.inputs = card->generated_inputs;
	card->generated.input_count = count;
	card->generated.outputs = &card->generated_output;
	card->generated.output_count = 1;
	card->action = &card->generated;
	return true;
}

static sp_status declare_call(
	sp_graph *graph, node *card, yyjson_val *value, sp_diagnostic *diag)
{
	const char *name = sp_string(value);
	card->target = sp_project_pipeline(graph->project, name);
	if (!card->target || card->settings)
		return sp_fail(diag, "%s: invalid call target", card->id);
	card->kind = CALL_CARD;
	if (!generated_ports(
		    card, card->target->input_count, card->target->result_type))
		return sp_fail(diag, "could not allocate call ports");
	if (card->target->result_optional)
		card->generated_output.flags = SP_OPTIONAL;
	for (size_t i = 0; i < card->target->input_count; ++i) {
		const sp_parameter *param = card->target->inputs + i;
		card->generated_inputs[i] = {param->name, param->type,
			param->mode == SP_REQUIRED_ARGUMENT
				? 0u
				: unsigned(SP_OPTIONAL)};
	}
	return SP_OK;
}

static bool optional_signature(const char **slot, const char *member)
{
	char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	int n = snprintf(type, sizeof(type), "optional<%s>", member);
	return n > 0 && size_t(n) < sizeof(type) && set_type(slot, type);
}

static sp_status declare_optional_call(sp_graph *graph, node *card,
	sp_diagnostic *diag)
{
	const char *name = sp_string(yyjson_obj_get(card->settings, "pipeline"));
	const sp_pipeline *def = sp_project_pipeline(graph->project, name);
	if (!def || yyjson_obj_size(card->settings) != 1)
		return sp_fail(diag, "%s: invalid pipeline setting", card->id);
	if (def->input_count != 1 ||
	    def->inputs[0].mode != SP_REQUIRED_ARGUMENT)
		return sp_fail(diag, "%s: %s needs one required input",
			card->id, name);

	/* The generated port's optional flag supplies the outer wrapper.
	 * Its member type is the callee's published result for Map and
	 * the contained type of that result for Flat Map. */
	const char *result = def->result_type;
	char member[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	if (card->call_mode == SP_CALL_FLAT_MAP && !def->result_optional) {
		if (sp_composite_arity(result) != 1 ||
		    !sp_composite_member(result, 0, member, sizeof(member)))
			return sp_fail(diag, "%s: %s needs an optional result",
				card->id, name);
		result = member;
	}
	bool nested = card->call_mode == SP_CALL_MAP && def->result_optional;
	if (!(nested ? optional_signature(card->raw_types, result) :
	      set_type(card->raw_types, result)) ||
	    !generated_ports(card, 1, card->raw_types[0]))
		return sp_fail(diag, "%s: invalid Optional call ports", card->id);
	card->kind = CALL_CARD;
	card->target = def;
	card->generated_inputs[0] = {"value", def->inputs[0].type, 0};
	card->generated_output.flags = SP_OPTIONAL;
	return SP_OK;
}

static sp_status declare_record(
	sp_graph *graph, node *card, const char *name, sp_diagnostic *diag)
{
	const char *type = sp_string(yyjson_obj_get(card->settings, "type"));
	card->record = sp_project_record(graph->project, type);
	bool make = !strcmp(name, "record.make");
	if (!card->record ||
		yyjson_obj_size(card->settings) != (make ? 1u : 2u))
		return sp_fail(diag, "%s: invalid record settings", card->id);
	if (make) {
		card->kind = MAKE_RECORD_CARD;
		if (!generated_ports(card, card->record->field_count, type))
			return sp_fail(diag, "could not allocate record ports");
		for (size_t i = 0; i < card->record->field_count; ++i) {
			const sp_record_field *field = card->record->fields + i;
			card->generated_inputs[i] = {field->name, field->type,
				field->optional ? unsigned(SP_OPTIONAL) : 0u};
		}
		return SP_OK;
	}
	const char *key = sp_string(yyjson_obj_get(card->settings, "field"));
	const sp_record_field *field = sp_record_find_field(card->record, key);
	if (!field)
		return sp_fail(diag, "%s: unknown record field", card->id);
	card->kind = GET_RECORD_CARD;
	card->field = field - card->record->fields;
	if (!generated_ports(card, 1, field->type))
		return sp_fail(diag, "could not allocate record ports");
	card->generated_output.flags = field->optional ? SP_OPTIONAL : 0;
	card->generated_inputs[0] = {"record", type, 0};
	return SP_OK;
}

static bool set_output_type(node *card, size_t port, const char *type)
{
	if (!(card->action->outputs[port].flags & SP_OPTIONAL))
		return set_type(card->types + port, type);
	char wrapped[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	int n = snprintf(wrapped, sizeof(wrapped), "optional<%s>", type);
	return n > 0 && static_cast<size_t>(n) < sizeof(wrapped) &&
	       set_type(card->raw_types + port, type) &&
	       set_type(card->types + port, wrapped);
}

static const char *callback_type(const node *card, size_t port)
{
	return card->raw_types[port] ? card->raw_types[port] :
		card->types[port];
}

static sp_status declare_outputs(sp_graph *graph, node *card,
	sp_diagnostic *diag)
{
	const sp_action *action = card->action;
	const sp_vmf_compiler *vmf = graph->registry->vmf;
	card->pipeline_owned_outputs =
		sp_registry_action_abi(graph->registry, action) == SP_ABI_V5;
	card->class_outputs = sp_registry_class_outputs(graph->registry, action);
	for (size_t j = 0; j < action->output_count; ++j) {
		const char *signature = action->outputs[j].type;
		if (generic_signature(signature) || (graph->project &&
		    graph->project->fixed_lists && vmf &&
		    vmf->field_batch(action)))
			continue;
		char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
		if (!resolve_type(graph, card, signature, type, sizeof(type)) ||
		    !scope_type(graph, type) || !set_output_type(card, j, type))
			return sp_fail(diag, "%s: invalid type setting", card->id);
	}
	return SP_OK;
}

static bool qualify_subcard(node *card, const node *owner, const char *scope,
	const char *id)
{
	const size_t size = strlen(owner->id) + strlen(scope) + strlen(id) + 1;
	card->owned_id = static_cast<char *>(malloc(size));
	if (!card->owned_id)
		return false;
	snprintf(card->owned_id, size, "%s%s%s", owner->id, scope, id);
	card->id = card->owned_id;
	return true;
}

static yyjson_doc *vmf_schema_settings(const node *schema, yyjson_val *source)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return nullptr;
	yyjson_mut_val *root = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, root);
	bool ok = root;
	for (size_t i = 0; ok && i < schema->action->setting_count; ++i) {
		const char *name = schema->action->settings[i].name;
		yyjson_val *value = yyjson_obj_get(source, name);
		if (value) {
			yyjson_mut_val *copy = yyjson_val_mut_copy(doc, value);
			ok = copy && yyjson_mut_obj_add_val(doc, root, name, copy);
		}
	}
	size_t size = 0;
	char *json = ok ? yyjson_mut_write(doc, 0, &size) : nullptr;
	yyjson_mut_doc_free(doc);
	yyjson_doc *settings = json ? yyjson_read(json, size, 0) : nullptr;
	free(json);
	return settings;
}

static sp_status declare_vmf_message(sp_graph *graph, node *owner,
	yyjson_val *mappings, size_t *next, sp_diagnostic *diag)
{
	if (!graph->project || !graph->project->fixed_lists ||
		(mappings && !yyjson_is_arr(mappings)) ||
		yyjson_obj_size(owner->inputs))
		return sp_fail(diag, "%s: VMF Message requires a v3 project "
			"and inputs on its sub-cards", owner->id);
	node *schema = graph->nodes + (*next)++;
	schema->action = find_action(graph->registry, "vmf.layout");
	owner->action = find_action(graph->registry, "vmf.message-assembly");
	if (!schema->action || !owner->action)
		return sp_fail(diag, "%s: VMF assembly unavailable", owner->id);
	owner->vmf_schema = schema;
	owner->vmf_mapping_count = yyjson_arr_size(mappings);
	if (!qualify_subcard(schema, owner, "/", "schema"))
		return sp_fail(diag, "%s: could not allocate schema ID", owner->id);
	schema->owned_settings = vmf_schema_settings(schema, owner->settings);
	if (!schema->owned_settings)
		return sp_fail(diag, "%s: could not build schema settings", owner->id);
	schema->settings = yyjson_doc_get_root(schema->owned_settings);
	if (declare_outputs(graph, schema, diag) != SP_OK)
		return SP_ERROR;
	size_t i, size;
	yyjson_val *mapping;
	yyjson_arr_foreach(mappings, i, size, mapping) {
		node *card = graph->nodes + (*next)++;
		const char *id = sp_string(yyjson_obj_get(mapping, "id"));
		const char *name = sp_string(yyjson_obj_get(mapping, "action"));
		card->settings = yyjson_obj_get(mapping, "settings");
		card->inputs = yyjson_obj_get(mapping, "inputs");
		if (!id || !*id || strlen(id) > 63 ||
			(card->settings && !yyjson_is_obj(card->settings)) ||
			(card->inputs && !yyjson_is_obj(card->inputs)) ||
			yyjson_obj_size(mapping) !=
				2u + !!card->settings + !!card->inputs)
			return sp_fail(diag, "%s: invalid sub-card %zu",
				owner->id, i + 1);
		if (!qualify_subcard(card, owner, "/subcard/", id))
			return sp_fail(diag, "%s: could not allocate sub-card ID",
				owner->id);
		for (node *previous = schema + 1; previous != card; ++previous)
			if (!strcmp(previous->id, card->id))
				return sp_fail(diag, "%s: duplicate sub-card ID",
					card->id);
		card->vmf_owner = owner;
		card->action = find_action(graph->registry, name);
		if (!graph->registry->vmf->subcard_action(card->action))
			return sp_fail(diag, "%s: unsupported sub-card action %s",
				card->id, name ? name : "(missing)");
		if (check_settings(graph->registry, card, diag) != SP_OK ||
			declare_outputs(graph, card, diag) != SP_OK)
			return SP_ERROR;
	}
	return SP_OK;
}

static bool lattice_output_name_valid(const char *name)
{
	return name && *name && strlen(name) <= 63 && !strchr(name, '.') &&
		strcmp(name, "message");
}

static yyjson_doc *lattice_source_settings(const node *source,
	const char *const *components, size_t count, bool all_components)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	if (!doc)
		return nullptr;
	yyjson_mut_val *root = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, root);
	bool valid = root;
	if (source->settings) {
		size_t index, size;
		yyjson_val *key, *value;
		yyjson_obj_foreach(source->settings, index, size, key, value) {
			yyjson_mut_val *copy = yyjson_val_mut_copy(doc, value);
			valid = copy && yyjson_mut_obj_add_val(doc, root,
				yyjson_get_str(key), copy);
			if (!valid)
				break;
		}
	}
	if (all_components)
		valid = valid && yyjson_mut_obj_add_bool(doc, root,
			"include_all_components", true);
	else {
		yyjson_mut_val *list = yyjson_mut_obj_add_arr(doc, root,
			"components");
		valid = valid && list;
		for (size_t i = 0; valid && i < count; ++i)
			valid = yyjson_mut_arr_add_str(doc, list, components[i]);
	}
	size_t size = 0;
	char *json = valid ? yyjson_mut_write(doc, 0, &size) : nullptr;
	yyjson_mut_doc_free(doc);
	yyjson_doc *settings = json ? yyjson_read(json, size, 0) : nullptr;
	free(json);
	return settings;
}

/* Each selected source output becomes a typed accessor over the source's
 * root message. Its path also supplies the Entity component subscription.
 */
static sp_status declare_lattice_source(sp_graph *graph, node *owner,
	yyjson_val *mappings, size_t *next, sp_diagnostic *diag)
{
	const sp_lattice_compiler *lattice = graph->registry->lattice;
	if (!lattice || (mappings && !yyjson_is_arr(mappings)))
		return sp_fail(diag, "%s: invalid Lattice output sub-cards",
			owner->id);
	owner->lattice_mapping = graph->nodes + *next;
	owner->lattice_mapping_count = yyjson_arr_size(mappings);
	char component_names[SP_PORT_LIMIT][64] = {};
	const char *components[SP_PORT_LIMIT] = {};
	size_t component_count = 0;
	bool all_components = false;
	size_t i, size;
	yyjson_val *mapping;
	yyjson_arr_foreach(mappings, i, size, mapping) {
		node *card = graph->nodes + (*next)++;
		const char *id = sp_string(yyjson_obj_get(mapping, "id"));
		const char *name = sp_string(yyjson_obj_get(mapping, "action"));
		card->settings = yyjson_obj_get(mapping, "settings");
		if (!lattice_output_name_valid(id) || !name ||
			!yyjson_is_obj(card->settings) ||
			yyjson_obj_size(mapping) != 3)
			return sp_fail(diag, "%s: invalid Lattice output sub-card %zu",
				owner->id, i + 1);
		if (!qualify_subcard(card, owner, "/subcard/", id))
			return sp_fail(diag, "%s: could not allocate sub-card ID",
				owner->id);
		for (node *previous = owner->lattice_mapping; previous != card;
		     ++previous)
			if (!strcmp(previous->lattice_output, id))
				return sp_fail(diag, "%s: duplicate Lattice output %s",
					owner->id, id);
		card->lattice_owner = owner;
		card->lattice_output = id;
		card->action = find_action(graph->registry, name);
		if (!lattice->subcard_action(card->action))
			return sp_fail(diag, "%s: unsupported Lattice output action %s",
				card->id, name);
		if (check_settings(graph->registry, card, diag) != SP_OK ||
			declare_outputs(graph, card, diag) != SP_OK)
			return SP_ERROR;
		size_t bytes = 0;
		char *settings = yyjson_val_write(card->settings, 0, &bytes);
		if (!settings)
			return sp_fail(diag, "%s: could not copy settings", card->id);
		char component[64] = {};
		bool all = false;
		sp_diagnostic detail = {};
		sp_status status = lattice->subcard_subscription(card->action,
			{settings, bytes}, component, sizeof(component), &all, &detail);
		free(settings);
		if (status != SP_OK)
			return sp_fail(diag, "%s: %s", card->id,
				*detail.text ? detail.text :
					"could not resolve Lattice subscription");
		all_components |= all;
		bool known = false;
		for (size_t j = 0; j < component_count; ++j)
			known |= !strcmp(components[j], component);
		if (*component && !known) {
			strcpy(component_names[component_count], component);
			components[component_count] = component_names[component_count];
			++component_count;
		}
	}
	owner->owned_settings = lattice_source_settings(owner, components,
		component_count, all_components);
	if (!owner->owned_settings)
		return sp_fail(diag, "%s: could not build Lattice settings",
			owner->id);
	owner->settings = yyjson_doc_get_root(owner->owned_settings);
	return SP_OK;
}

static sp_status declare_nodes(const sp_registry *registry, sp_graph *graph,
	yyjson_val *nodes, sp_diagnostic *diag)
{
	size_t i, count;
	yyjson_val *value;
	bool source = false;
	size_t next = graph->visible_count;
	yyjson_arr_foreach(nodes, i, count, value)
	{
		const char *id = sp_string(yyjson_obj_get(value, "id"));
		yyjson_val *action_name = yyjson_obj_get(value, "action");
		yyjson_val *call_name = yyjson_obj_get(value, "call");
		const char *name = sp_string(action_name);
		yyjson_val *label_value = yyjson_obj_get(value, "label");
		const char *label = sp_string(label_value);
		yyjson_val *settings = yyjson_obj_get(value, "settings");
		yyjson_val *inputs = yyjson_obj_get(value, "inputs");
		yyjson_val *subcards = yyjson_obj_get(value, "subcards");
		const bool message = registry->vmf && name &&
			!strcmp(name, "vmf.message");
		if (!id || !*id || strlen(id) > 63 || find_node(graph, id))
			return sp_fail(
				diag, "card %zu: invalid or duplicate id", i);
		if (label_value && !valid_label(label))
			return sp_fail(diag,
				"%s: label must contain 1–%u bytes "
				"of text without control characters",
				id, SP_LABEL_LIMIT);
		if (!!action_name == !!call_name ||
			(settings && !yyjson_is_obj(settings)) ||
			(inputs && !yyjson_is_obj(inputs)) ||
			(subcards && !yyjson_is_arr(subcards)) ||
			yyjson_obj_size(value) !=
				2u + !!label_value + !!settings + !!inputs + !!subcards)
			return sp_fail(diag, "%s: invalid card properties", id);
		node *card = graph->nodes + i;
		card->id = id;
		card->label = label;
		card->settings = settings;
		card->inputs = inputs;
		if (graph->project)
			card->call_mode = sp_optional_call_mode(name);
		if (graph->project && card->call_mode != SP_CALL_DIRECT) {
			if (declare_optional_call(graph, card, diag) != SP_OK)
				return SP_ERROR;
		} else if (graph->project && call_name) {
			if (declare_call(graph, card, call_name, diag) != SP_OK)
				return SP_ERROR;
		} else if (graph->project && name &&
			   (!strcmp(name, "record.make") ||
				   !strcmp(name, "record.get"))) {
			if (declare_record(graph, card, name, diag) != SP_OK)
				return SP_ERROR;
		} else {
			card->action = find_action(registry, name);
			if (!card->action && name &&
			    (!strcmp(name, "lattice.field.path") ||
			     !strcmp(name, "lattice.field.info")))
				return sp_fail(diag, "%s: %s was removed; use "
					"the source's message output with a "
					"typed lattice.get.* accessor or "
					"lattice.each-item", id, name);
			if (!card->action || (registry->vmf &&
			    registry->vmf->internal_action(card->action)))
				return sp_fail(diag, "%s: unknown action %s",
					id, name ? name : "(missing)");
			card->producer =
				sp_registry_producer(registry, card->action);
			bool source = card->action->flags & SP_SOURCE;
			bool lattice_source = registry->lattice &&
				registry->lattice->source_action(card->action);
			if (subcards && !message && !lattice_source)
				return sp_fail(diag, "%s: unsupported sub-cards", id);
			if (source && !card->producer && graph->project &&
				graph->project->fixed_lists)
				return sp_fail(diag,
					"%s: source needs v4 producer ABI", id);
			if (graph->project && graph->project->fixed_lists &&
				!strcmp(name, "array.make"))
				card->action = sp_fixed_array_action();
			if (graph->clause && !sp_callable(card->action) &&
			    strcmp(name, "core.comment"))
				return sp_fail(
					diag, "%s: %s is entry-only", id, name);
			if (check_settings(registry, card, diag) != SP_OK)
				return SP_ERROR;
			if (lattice_source &&
				declare_lattice_source(graph, card, subcards, &next,
						       diag) != SP_OK)
				return SP_ERROR;
			if (message &&
				declare_vmf_message(graph, card, subcards, &next,
						    diag) != SP_OK)
				return SP_ERROR;
		}
		const sp_action *action = card->action;
		if (declare_outputs(graph, card, diag) != SP_OK)
			return SP_ERROR;
		if (action == sp_fixed_array_action()) {
			const char *item =
				sp_string(yyjson_obj_get(settings, "type"));
			size_t length = yyjson_obj_size(inputs);
			char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			if (length > SP_PORT_LIMIT ||
			    !sp_list_name(type, item, length, sizeof(type)) ||
			    !set_type(card->types, type))
				return sp_fail(
					diag, "%s: invalid list size", id);
		}
		source |= (action->flags & SP_SOURCE) != 0;
	}
	return source || graph->clause
		       ? SP_OK
		       : sp_fail(diag, "flow needs a source card");
}

static const char *declared_binding_type(sp_graph *graph, yyjson_val *value)
{
	const char *type = sp_string(yyjson_obj_get(value, "type"));
	if (type)
		return type;
	const char *var = sp_string(yyjson_obj_get(value, "var"));
	if (graph->clause && var) {
		for (size_t i = 0; i < graph->clause->variable_count; ++i) {
			const sp_variable *variable =
				graph->clause->variables + i;
			if (!strcmp(variable->name, var))
				return variable->type;
		}
	}
	const char *id = sp_string(yyjson_obj_get(value, "node"));
	node *source = find_node(graph, id);
	const char *output = sp_string(yyjson_obj_get(value, "output"));
	if (!source || !output)
		return nullptr;
	node *mapping = find_lattice_output(source, output);
	if (mapping)
		return mapping->types[0];
	for (size_t i = 0; i < source->action->output_count; ++i)
		if (!strcmp(source->action->outputs[i].name, output))
			return source->types[i];
	return nullptr;
}

static sp_status infer_ports(sp_graph *graph, node *card, bool *ready,
	sp_diagnostic *diag)
{
	type_substitutions sub = {};
	const sp_action *action = card->action;
	for (size_t i = 0; i < action->input_count; ++i) {
		const sp_port &port = action->inputs[i];
		if (!generic_signature(port.type))
			continue;
		for (size_t k = 0; k < SP_PORT_LIMIT; ++k) {
			char indexed[96];
			snprintf(indexed, sizeof(indexed), "%s.%zu",
				port.name, k);
			const char *key = port.flags & SP_INDEXED ?
				indexed : port.name;
			yyjson_val *value = yyjson_obj_get(card->inputs, key);
			if (!value) {
				if (!k && !(port.flags & SP_OPTIONAL))
					return sp_fail(diag,
						"%s.%s: required binding",
						card->id, key);
				break;
			}
			if ((port.flags & SP_OPTIONAL) &&
			    yyjson_is_true(yyjson_obj_get(value, "absent"))) {
				if (!(port.flags & SP_INDEXED))
					break;
				continue;
			}
			const char *type = declared_binding_type(graph, value);
			if (!type) {
				*ready = false;
				return SP_OK;
			}
			if (!infer_signature(&sub, port.type, type, true))
				return sp_fail(diag, "%s.%s: incompatible "
					"type %s", card->id, key, type);
			/* Resolve an array input's wildcard length as well as
			 * its element type when there is a single binding. */
			if (!(port.flags & SP_INDEXED) &&
			    port.type[strlen(port.type) - 1] == ']' &&
			    !set_type(card->input_signatures + i, type))
				return sp_fail(diag, "%s.%s: invalid list type",
					card->id, key);
			if (!(port.flags & SP_INDEXED))
				break;
		}
	}
	for (unsigned outputs = 0; outputs < 2; ++outputs) {
		const sp_port *ports = outputs ? action->outputs :
			action->inputs;
		size_t count = outputs ? action->output_count :
			action->input_count;
		for (size_t j = 0; j < count; ++j) {
			if ((!outputs && card->input_signatures[j]) ||
			    !generic_signature(ports[j].type))
				continue;
			char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			if (!substitute_signature(&sub, ports[j].type, type,
			    sizeof(type)) || !scope_type(graph, type) ||
			    !(outputs ? set_output_type(card, j, type) :
			    set_type(card->input_signatures + j, type)))
				return sp_fail(diag, "%s.%s: unresolved type",
					card->id, ports[j].name);
		}
	}
	return SP_OK;
}

static sp_status infer_batch(sp_graph *graph, node *card, bool *ready,
	sp_diagnostic *diag)
{
	const char *values = declared_binding_type(graph,
		yyjson_obj_get(card->inputs, "values"));
	const char *paths = declared_binding_type(graph,
		yyjson_obj_get(card->inputs, "occurrences"));
	if (!values || !paths) {
		*ready = false;
		return SP_OK;
	}
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	char resolved[SP_TYPE_MAX_BYTES + 1];
	size_t n, m;
	if (!sp_list_type(values, item, sizeof(item), &n) ||
	    !sp_list_type(paths, item, sizeof(item), &m) ||
	    n >= SP_LIST_TAIL || n != m ||
	    !sp_list_name(resolved, "field", n) ||
	    !set_output_type(card, 0, resolved))
		return sp_fail(diag, "%s: VMF values and occurrences need "
			"matching lengths", card->id);
	return SP_OK;
}

static sp_status resolve_signatures(sp_graph *graph, sp_diagnostic *diag)
{
	bool fixed = graph->project && graph->project->fixed_lists;
	const sp_vmf_compiler *vmf = graph->registry->vmf;
	/* Both generic ports and exact batch lengths may depend on cards
	 * declared later in the document. Publish only concrete outputs. */
	size_t previous = SIZE_MAX;
	for (;;) {
		size_t pending = 0;
		const char *waiting = nullptr;
		for (size_t i = 0; i < graph->count; ++i) {
			node *card = graph->nodes + i;
			if (card->resolved)
				continue;
			bool ready = true;
			sp_status status = fixed && vmf &&
				vmf->field_batch(card->action) ?
				infer_batch(graph, card, &ready, diag) :
				infer_ports(graph, card, &ready, diag);
			if (status != SP_OK)
				return status;
			card->resolved = ready;
			if (!ready) {
				++pending;
				waiting = card->id;
				continue;
			}
			for (size_t j = 0; fixed &&
			    j < card->action->output_count; ++j)
				if (!sp_fixed_type(card->types[j]))
					return sp_fail(diag, "%s.%s: output "
						"needs a fixed type", card->id,
						card->action->outputs[j].name);
		}
		if (!pending)
			return SP_OK;
		if (pending >= previous)
			return sp_fail(diag, "%s: unresolved input type",
				waiting);
		previous = pending;
	}
}

static bool variable_can_be_absent(const sp_graph *graph,
	const sp_variable *var)
{
	const sp_parameter *param = graph->definition->inputs + var->argument;
	if (var->origin == SP_VARIABLE_ARGUMENT)
		return param->mode != SP_REQUIRED_ARGUMENT &&
		       graph->clause->patterns[var->argument].tag !=
		       SP_MATCH_PRESENT;
	if (var->origin != SP_VARIABLE_FIELD)
		return false;
	const sp_record *record =
		sp_project_record(graph->project, param->type);
	return record && record->fields[var->field].optional;
}

static sp_status connect_binding(sp_graph *graph, binding *bind,
	const char *expected, const char *card_id, const char *name,
	yyjson_val *value, bool startup, sp_diagnostic *diag)
{
	const char *actual = declared_binding_type(graph, value);
	const char *callback = expected;
	char member[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	char wrapped[sizeof(member)];
	if (actual && strcmp(expected, actual)) {
		if (sp_composite_arity(expected) == 1 &&
		    sp_composite_member(expected, 0, member, sizeof(member)) &&
		    binding_type(graph, member, actual)) {
			int n = snprintf(wrapped, sizeof(wrapped),
				"optional<%s>", actual);
			if (n <= 0 || static_cast<size_t>(n) >= sizeof(wrapped))
				return sp_fail(diag, "%s.%s: type is too long",
					card_id, name);
			bind->lift = true;
			callback = wrapped;
			expected = actual;
		} else if (sp_composite_arity(actual) == 1 &&
		    bind->mode != SP_REQUIRED_ARGUMENT &&
		    sp_composite_member(actual, 0, member, sizeof(member)) &&
		    binding_type(graph, expected, member)) {
			bind->unwrap = true;
			callback = member;
			expected = actual;
		} else if (binding_type(graph, expected, actual)) {
			callback = actual;
		}
	}
	if (!set_type(&bind->type, callback))
		return sp_fail(diag, "%s.%s: invalid type", card_id, name);
	if (!value) {
		bind->may_be_absent = true;
		if (bind->mode != SP_REQUIRED_ARGUMENT)
			return SP_OK;
		return sp_fail(diag, "%s.%s: required binding", card_id, name);
	}
	if (graph->project && bind->mode != SP_REQUIRED_ARGUMENT &&
		yyjson_obj_size(value) == 1 &&
		yyjson_is_true(yyjson_obj_get(value, "absent"))) {
		bind->may_be_absent = true;
		return SP_OK;
	}
	yyjson_val *literal = yyjson_obj_get(value, "value");
	if (literal && yyjson_obj_size(value) == 2) {
		const char *type = sp_string(yyjson_obj_get(value, "type"));
		bool fixed = graph->project && graph->project->fixed_lists;
		if (!scope_type(graph, type) ||
			(fixed && !sp_fixed_type(type)) ||
			!binding_type(graph, expected, type))
			return sp_fail(diag, "%s.%s: invalid typed literal",
				card_id, name);
		sp_diagnostic detail = {};
		bind->literal.value = sp_from_json(
			graph->registry, type, literal, &detail, 0, fixed);
		if (!bind->literal.value)
			return sp_fail(diag, "%s.%s: invalid typed literal%s%s",
				card_id, name, *detail.text ? ": " : "",
				detail.text);
		return SP_OK;
	}
	const char *var = sp_string(yyjson_obj_get(value, "var"));
	if (graph->clause && var && yyjson_obj_size(value) == 1 && !startup) {
		for (size_t i = 0; i < graph->clause->variable_count; ++i) {
			const sp_variable *variable =
				graph->clause->variables + i;
			if (strcmp(variable->name, var))
				continue;
			if (!binding_type(graph, expected, variable->type))
				return sp_fail(diag,
					"%s.%s: expected %s, got %s", card_id,
					name, expected, variable->type);
			bind->may_be_absent =
				variable_can_be_absent(graph, variable);
			if (bind->mode == SP_REQUIRED_ARGUMENT &&
			    sp_composite_arity(bind->type) != 1 &&
			    bind->may_be_absent)
				return sp_fail(diag, "%s.%s: clause binding %s "
					"can be absent", card_id, name, var);
			bind->variable = i + 1;
			return SP_OK;
		}
		return sp_fail(
			diag, "%s.%s: unknown variable %s", card_id, name, var);
	}
	const char *id = sp_string(yyjson_obj_get(value, "node"));
	const char *output = sp_string(yyjson_obj_get(value, "output"));
	node *producer = find_node(graph, id);
	if (!producer || !output || yyjson_obj_size(value) != 2)
		return sp_fail(
			diag, "%s.%s: invalid output reference", card_id, name);
	node *mapping = find_lattice_output(producer, output);
	if (mapping) {
		const char *type = mapping->types[0];
		if (!binding_type(graph, expected, type))
			return sp_fail(diag, "%s.%s: expected %s, got %s",
				card_id, name, expected, type);
		if (startup)
			return sp_fail(diag, "%s.%s: needs a startup value",
				card_id, name);
		bind->producer = mapping;
		bind->upstream = mapping->out;
		return SP_OK;
	}
	for (size_t i = 0; i < producer->action->output_count; ++i) {
		if (strcmp(output, producer->action->outputs[i].name))
			continue;
		const char *type = producer->types[i];
		if (!binding_type(graph, expected, type))
			return sp_fail(diag, "%s.%s: expected %s, got %s",
				card_id, name, expected, type);
		if (startup && !(producer->action->flags & SP_STARTUP))
			return sp_fail(diag, "%s.%s: needs a startup value",
				card_id, name);
		bind->producer = producer;
		bind->upstream = producer->out + i;
		return SP_OK;
	}
	return sp_fail(
		diag, "%s.%s: unknown output %s.%s", card_id, name, id, output);
}

static sp_status bind_input(sp_graph *graph, node *card, const sp_port *port,
	const char *type, const char *name, yyjson_val *value,
	sp_diagnostic *diag)
{
	if (card->input_count == SP_PORT_LIMIT)
		return sp_fail(diag, "%s: too many inputs", card->id);
	size_t index = card->input_count++;
	binding *bind = card->in + index;
	if (card->call_mode != SP_CALL_DIRECT) {
		if (!value)
			return sp_fail(diag, "%s.%s: required binding",
				card->id, name);
		const char *actual = declared_binding_type(graph, value);
		char member[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
		card->unwrap_call_argument = sp_composite_arity(actual) == 1 &&
			sp_composite_member(actual, 0, member, sizeof(member));
		const char *argument = card->unwrap_call_argument ?
			member : actual;
		if (!argument || !binding_type(graph, type, argument))
			return sp_fail(diag, "%s.%s: expected optional<%s>",
				card->id, name, type);
		/* Passing an already-present T into this call needs no
		 * temporary Some(T). Bind the wire's actual type, including
		 * the concrete length of a list accepted by a T[N] callee. */
		bind->mode = SP_OPTIONAL_ARGUMENT;
		return connect_binding(graph, bind, actual, card->id, name,
			value, false, diag);
	}
	bind->mode = card->target ? card->target->inputs[index].mode
		     : (port->flags & SP_OPTIONAL) ? SP_OPTIONAL_ARGUMENT
						   : SP_REQUIRED_ARGUMENT;
	if (!index && graph->registry->vmf &&
	    graph->registry->vmf->is_encoder(card->action) &&
	    (!graph->project || value))
		bind->mode = SP_REQUIRED_ARGUMENT;
	return connect_binding(graph, bind, type, card->id, name, value,
		card->action->flags & SP_STARTUP, diag);
}

static void bind_vmf_output(node *card, node *source, sp_argument_mode mode)
{
	binding *bind = card->in + card->input_count++;
	bind->producer = source;
	bind->upstream = source->out;
	bind->mode = mode;
	bind->unwrap = mode != SP_REQUIRED_ARGUMENT && source->raw_types[0];
	bind->type = sp_type_intern(bind->unwrap ? source->raw_types[0] :
		source->types[0]);
}

static void bind_lattice_output(node *card, node *source)
{
	binding *bind = card->in + card->input_count++;
	bind->producer = source;
	bind->upstream = source->out;
	bind->mode = SP_REQUIRED_ARGUMENT;
	bind->type = sp_type_intern(source->types[0]);
}

static bool binding_assigned(const binding *bind)
{
	return bind->producer || bind->variable || bind->literal.value;
}

static sp_status bind_nodes(sp_graph *graph, sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->nodes + i;
		if (card->lattice_owner) {
			bind_lattice_output(card, card->lattice_owner);
			continue;
		}
		if (card->vmf_schema) {
			bind_vmf_output(card, card->vmf_schema,
				SP_REQUIRED_ARGUMENT);
			for (size_t j = 0; j < card->vmf_mapping_count; ++j)
				bind_vmf_output(card, card->vmf_schema + 1 + j,
					SP_OPTIONAL_ARGUMENT);
			continue;
		}
		size_t seen = 0;
		for (size_t j = 0; j < card->action->input_count; ++j) {
			const sp_port *port = card->action->inputs + j;
			char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			const char *signature = card->input_signatures[j] ?
				card->input_signatures[j] : port->type;
			if (!resolve_type(graph, card, signature, type,
			                  sizeof(type)) ||
				(strcmp(type, "any") &&
					!scope_type(graph, type)))
				return sp_fail(diag, "%s: invalid type setting",
					card->id);
			if (!(port->flags & SP_INDEXED)) {
				yyjson_val *val = yyjson_obj_get(
					card->inputs, port->name);
				if (card->vmf_owner &&
				    !strcmp(port->name, "layout")) {
					if (val)
						return sp_fail(diag, "%s: layout"
							" is supplied by the "
							"message", card->id);
					bind_vmf_output(card, card->vmf_owner->vmf_schema,
						SP_OPTIONAL_ARGUMENT);
					continue;
				}
				seen += val != nullptr;
				if (bind_input(graph, card, port, type,
					    port->name, val, diag) != SP_OK)
					return SP_ERROR;
				continue;
			}
			size_t n = 0;
			for (; n < SP_PORT_LIMIT; ++n) {
				char name[128];
				snprintf(name, sizeof(name), "%s.%zu",
					port->name, n);
				yyjson_val *value =
					yyjson_obj_get(card->inputs, name);
				if (!value)
					break;
				++seen;
				if (bind_input(graph, card, port, type, name,
					    value, diag) != SP_OK)
					return SP_ERROR;
			}
			if (!n && !(port->flags & SP_OPTIONAL) &&
				card->action != sp_fixed_array_action())
				return sp_fail(diag, "%s.%s: needs an input",
					card->id, port->name);
		}
		if (seen != yyjson_obj_size(card->inputs))
			return sp_fail(diag,
				"%s: unknown, duplicate, or gapped input",
				card->id);
		if (graph->registry->vmf &&
		    graph->registry->vmf->is_encoder(card->action) &&
		    !binding_assigned(card->in) &&
		    !binding_assigned(card->in + 1))
			return sp_fail(diag, "%s: provide a layout or payload",
				card->id);
	}
	return SP_OK;
}

static bool ready(const node *card)
{
	if (card->vmf_owner && !card->vmf_owner->vmf_schema->ordered)
		return false;
	for (size_t i = 0; i < card->input_count; ++i) {
		const node *producer = card->in[i].producer;
		if (producer && !producer->ordered)
			return false;
	}
	return true;
}

static sp_status order_nodes(sp_graph *graph, sp_diagnostic *diag)
{
	size_t placed = 0;
	while (placed < graph->count) {
		size_t before = placed;
		for (size_t i = 0; i < graph->count; ++i) {
			node *card = graph->nodes + i;
			if (!card->ordered && ready(card)) {
				card->ordered = true;
				card->order_index = placed;
				graph->order[placed++] = card;
			}
		}
		if (placed == before)
			return sp_fail(
				diag, "flow contains a dependency cycle");
	}
	return SP_OK;
}

static sp_status assign_domains(sp_graph *graph, sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		bool linked = false;
		for (size_t j = 0; j < card->input_count; ++j) {
			const node *source = card->in[j].producer;
			if (!source || (source->action->flags & SP_STARTUP))
				continue;
			const node *domain = source->domain;
			if (source->producer &&
				!(source->action->flags & SP_SOURCE))
				domain = source;
			if (linked && card->domain != domain)
				return sp_fail(diag, "%s: mixed event domains",
					card->id);
			card->domain = domain;
			linked = true;
		}
	}
	return SP_OK;
}

/* Independent root sources are polled one at a time. A card driven by
 * either root can require a plain input only if that input is available
 * on every root that activates the card. */
static sp_status check_source_inputs(sp_graph *graph, sp_diagnostic *diag)
{
	if (graph->clause)
		return SP_OK;
	size_t roots = 0;
	for (size_t i = 0; i < graph->count; ++i)
		roots += !!(graph->nodes[i].action->flags & SP_SOURCE);
	if (roots < 2)
		return SP_OK;
	enum availability { CONSTANT, AVAILABLE, INACTIVE };
	auto *state = static_cast<availability *>(
		calloc(graph->count, sizeof(availability)));
	if (!state)
		return sp_fail(diag, "could not check source dependencies");
	for (size_t k = 0; k < graph->count; ++k) {
		if (!(graph->order[k]->action->flags & SP_SOURCE))
			continue;
		for (size_t i = 0; i < graph->count; ++i) {
			node *card = graph->order[i];
			if (card->action->flags & SP_SOURCE) {
				state[i] = i == k ? AVAILABLE : INACTIVE;
				continue;
			}
			bool active = false, dependent = false;
			const binding *missing = nullptr;
			for (size_t j = 0; j < card->input_count; ++j) {
				binding *bind = card->in + j;
				if (!bind->producer)
					continue;
				availability source =
					state[bind->producer->order_index];
				bind->may_be_absent |= source == INACTIVE;
				active |= source == AVAILABLE;
				dependent |= source != CONSTANT;
				if (source == INACTIVE &&
				    bind->mode == SP_REQUIRED_ARGUMENT &&
				    sp_composite_arity(bind->type) != 1)
					missing = bind;
			}
			if (active && missing) {
				free(state);
				return sp_fail(diag, "%s: required input from "
					"%s is unavailable on events from %s",
					card->id, missing->producer->id,
					graph->order[k]->id);
			}
			state[i] = active ? AVAILABLE :
				dependent ? INACTIVE : CONSTANT;
		}
	}
	free(state);
	return SP_OK;
}

static bool within_output_bound(
	const node *card, size_t port, const sp_value *value)
{
	if (card->class_outputs && value &&
		!sp_memory_is_account_class(value, card->account))
		return false;
	const sp_value_bound *bound = card->output_bounds + port;
	if (!bound->bounded || !value)
		return true;
	if (sp_composite_arity(sp_value_type(value)))
		return bound->bytes % sizeof(sp_value *) == 0 &&
		       sp_get_count(value) <= bound->bytes / sizeof(sp_value *);
	char element[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length = 0;
	if (sp_list_type(sp_value_type(value), element, sizeof(element),
	    &length))
		return bound->bytes % sizeof(sp_value *) == 0 &&
		       sp_get_count(value) <= bound->bytes / sizeof(sp_value *);
	if (!strcmp(sp_value_type(value), "json")) {
		size_t content = 0;
		if (!sp_json_content_bound(value, &content))
			return false;
		if (bound->content_bounded && content > bound->content_bytes)
			return false;
		if (!bound->content_bounded &&
			!(card->buffered_outputs & (UINT64_C(1) << port)))
			return false;
	}
	if (card->inline_output[port]) {
		size_t size = 0;
		return sp_value_inline_size(value, &size) &&
			size >= card->inline_size[port] && size <= bound->bytes;
	}
	sp_span span = sp_get_span(value);
	return !span.data || span.size <= bound->bytes;
}

struct invocation {
	node *card;
	sp_diagnostic *critical;
	bool rejected;
};

const char *sp_invocation_output_type(void *context, size_t port)
{
	return static_cast<invocation *>(context)->card->types[port];
}

static sp_status capture(void *context, size_t port, const sp_value *value)
{
	auto *call = static_cast<invocation *>(context);
	node *card = call->card;
	if (port >= card->action->output_count)
		return sp_fail(call->critical, "%s: undeclared output %zu",
			card->id, port);
	const char *type = callback_type(card, port);
	const char *name = card->action->outputs[port].name;
	if (card->out[port].value)
		return sp_fail(call->critical, "%s: duplicate output %s",
			card->id, name);
	if (!value || !sp_matches(type, sp_value_type(value)))
		return sp_fail(call->critical, "%s: output %s requires %s",
			card->id, name, type);
	if (!within_output_bound(card, port, value)) {
		call->rejected = true;
		return SP_ERROR;
	}
	card->out[port].value = card->pipeline_owned_outputs ?
		sp_value_copy_to_current_pool(value) :
		sp_internal_value_retain(value);
	if (!card->out[port].value) {
		call->rejected = true;
		return SP_ERROR;
	}
	return SP_OK;
}

static sp_value *wrap_optional(const sp_graph *graph, const char *type,
	const sp_value *value)
{
	sp_memory_account *previous =
		sp_memory_use_account(graph->lift_account);
	sp_value *wrapped = sp_make_optional_class(type, value, 0);
	sp_memory_use_account(previous);
	return wrapped;
}

static sp_status complete_outputs(const sp_graph *graph, node *card,
	bool wrap_outputs, sp_diagnostic *diag, sp_diagnostic *critical)
{
	size_t count = card->action->output_count;
	for (size_t i = 0; i < count; ++i) {
		const sp_value *value = card->out[i].value;
		if (card->raw_types[i]) {
			if (!wrap_outputs)
				continue;
			card->out[i].value =
				wrap_optional(graph, card->types[i], value);
			sp_value_release(value);
			if (!card->out[i].value)
				return sp_fail(diag, "%s: could not wrap %s",
					card->id,
					card->action->outputs[i].name);
		} else if (!value) {
			return sp_fail(critical, "%s: missing output %s",
				card->id, card->action->outputs[i].name);
		}
	}
	return SP_OK;
}

static sp_status invoke_action(const sp_graph *graph, node *card, uint64_t id,
	const sp_value *const *inputs, sp_diagnostic *diag,
	sp_diagnostic *critical, bool wrap_outputs = true)
{
	invocation call = {card, critical, false};
	sp_status status = card->action->invoke(card->state, id, inputs,
		card->input_count, capture, &call, diag);
	if (*critical->text || status != SP_OK)
		return *critical->text ? SP_ERROR : status;
	if (call.rejected)
		return sp_fail(critical, "%s: ignored a rejected output",
			card->id);
	return complete_outputs(graph, card, wrap_outputs, diag, critical);
}

static bool adapt_input(const sp_graph *graph, const binding *bind,
	const sp_value **value, const sp_value **owned)
{
	if (bind->lift || (!*value && bind->may_be_absent &&
	    sp_composite_arity(bind->type) == 1)) {
		*owned = wrap_optional(graph, bind->type, *value);
		*value = *owned;
		return *value != nullptr;
	}
	if (bind->unwrap)
		*value = sp_get_item(*value, 0);
	return true;
}

static void release_inputs(const sp_value *const *owned, size_t count)
{
	for (size_t i = 0; i < count; ++i)
		sp_value_release(owned[i]);
}

static const sp_value *startup_value(const binding *bind)
{
	if (bind->producer && (bind->producer->action->flags & SP_STARTUP))
		return bind->upstream->value;
	return bind->literal.value;
}

static sp_status prepare_nodes(sp_graph *graph, sp_diagnostic *diag)
{
	const sp_vmf_compiler *vmf = graph->registry->vmf;
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		const sp_value *inputs[SP_PORT_LIMIT];
		card->event_dependent = card->action->flags & SP_SOURCE;
		for (size_t j = 0; j < card->input_count; ++j) {
			const binding *bind = card->in + j;
			const node *producer = bind->producer;
			bool dependent = producer && (producer->producer ||
				producer->event_dependent);
			card->event_dependent |= dependent;
			inputs[j] = startup_value(bind);
			if ((card->action->flags & SP_STARTUP) &&
				bind->mode == SP_REQUIRED_ARGUMENT &&
				!inputs[j])
				return sp_fail(diag, "%s: absent startup input",
					card->id);
		}
		if (!graph->project && vmf &&
		    vmf->requires_layout(card->action) && !inputs[0])
			return sp_fail(diag, "%s: layout must bind at startup",
				card->id);
		bool encoder = vmf && vmf->is_encoder(card->action);
		if (encoder && !binding_assigned(card->in)) {
			const node *assembly = card->in[1].producer;
			if (inputs[1])
				inputs[0] = vmf->payload_layout(inputs[1]);
			else if (assembly &&
				 vmf->payload_takes_layout(assembly->action))
				inputs[0] = startup_value(assembly->in);
		}
		sp_diagnostic detail = {};
		const sp_value *owned[SP_PORT_LIMIT] = {};
		sp_status status = SP_OK;
		for (size_t j = 0; j < card->input_count; ++j) {
			const binding *bind = card->in + j;
			if (!inputs[j] && binding_assigned(bind))
				continue;
			if (!adapt_input(graph, bind, inputs + j, owned + j)) {
				release_inputs(owned, j);
				return sp_fail(diag, "%s: could not wrap input",
					card->id);
			}
		}
		if (card->action->prepare || card->vmf_owner) {
			size_t size = 2;
			char *data = card->settings
					     ? yyjson_val_write(
						       card->settings, 0, &size)
					     : nullptr;
			if (card->settings && !data) {
				release_inputs(owned, card->input_count);
				return sp_fail(diag, "could not copy settings");
			}
			sp_memory_account *previous_account =
				sp_memory_use_account(card->account);
			sp_settings settings = {data ? data : "{}", size};
			if (card->vmf_owner) {
				const node *schema = card->vmf_owner->vmf_schema;
				status = vmf->validate_subcard(card->action,
					schema->out[0].value, settings, inputs,
					card->input_count, &detail);
			}
			if (status == SP_OK && encoder)
				status = vmf->prepare_encoder(card->action,
					&card->state, settings, inputs,
					&card->vmf_encoder, &detail);
			else if (status == SP_OK && card->action->prepare)
				status = card->action->prepare(&card->state,
					settings, inputs, card->input_count, &detail);
			sp_memory_use_account(previous_account);
			free(data);
		}
		if (status == SP_OK && (card->action->flags & SP_STARTUP)) {
			sp_memory_account *previous_account =
				sp_memory_use_account(card->account);
			sp_diagnostic critical = {};
			status = invoke_action(graph, card, 0, inputs,
				&detail, &critical);
			if (*critical.text)
				detail = critical;
			sp_memory_use_account(previous_account);
		}
		release_inputs(owned, card->input_count);
		if (status != SP_OK)
			return sp_fail(diag, "%s: %s", card->id,
				*detail.text ? detail.text
					     : "startup validation failed");
	}
	return SP_OK;
}

static sp_status compile_term(sp_graph *graph, sp_diagnostic *diag)
{
	const sp_clause *clause = graph->clause;
	const sp_pipeline *target = clause->tail;
	graph->terminal_count = target ? target->input_count : 1;
	if (graph->terminal_count) {
		graph->terminal = static_cast<binding *>(
			calloc(graph->terminal_count, sizeof(binding)));
		if (!graph->terminal)
			return sp_fail(
				diag, "could not allocate clause bindings");
	}
	size_t seen = 0;
	for (size_t i = 0; i < graph->terminal_count; ++i) {
		binding *bind = graph->terminal + i;
		const sp_parameter *param =
			target ? target->inputs + i : nullptr;
		const char *name = param ? param->name : "value";
		const char *type =
			param ? param->type : graph->definition->result_type;
		bind->mode = param ? param->mode
			     : graph->definition->result_optional
				     ? SP_OPTIONAL_ARGUMENT
				     : SP_REQUIRED_ARGUMENT;
		yyjson_val *value =
			param ? yyjson_obj_get(clause->tail_inputs, name)
			      : clause->returned;
		seen += value != nullptr;
		if (connect_binding(graph, bind, type,
			    target ? "tailcall" : "return", name, value, false,
			    diag) != SP_OK)
			return SP_ERROR;
		if (bind->producer)
			bind->producer->needed = true;
	}
	if (target && seen != yyjson_obj_size(clause->tail_inputs))
		return sp_fail(diag, "unknown or duplicate tail argument");
	for (size_t i = graph->count; i; --i) {
		node *card = graph->order[i - 1];
		if (card->needed)
			for (size_t j = 0; j < card->input_count; ++j)
				if (card->in[j].producer)
					card->in[j].producer->needed = true;
	}
	return SP_OK;
}

/* Generic type inference and ordinary port binding can both encounter old
 * wires. On failure, point the author to the new source port in either case.
 */
static void diagnose_retired_output(sp_graph *graph, sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->nodes + i;
		size_t j, count;
		yyjson_val *key, *binding;
		yyjson_obj_foreach(card->inputs, j, count, key, binding) {
			if (!yyjson_equals_str(yyjson_obj_get(binding,
				    "output"), "event"))
				continue;
			node *source = find_node(graph, sp_string(
				yyjson_obj_get(binding, "node")));
			if (!source || !source->action->name ||
			    strcmp(source->action->name,
				    "lattice.entity.stream"))
				continue;
			sp_fail(diag, "%s.%s: %s.event was removed; use "
				"%s.message with a typed lattice.get.* "
				"accessor or lattice.each-item", card->id,
				yyjson_get_str(key), source->id, source->id);
			return;
		}
	}
}

static sp_status compile_cards(const sp_registry *registry, sp_graph *graph,
	yyjson_val *nodes, sp_diagnostic *diag)
{
	graph->registry = registry;
	graph->visible_count = yyjson_arr_size(nodes);
	graph->count = graph->visible_count;
	size_t index, count;
	yyjson_val *value;
	yyjson_arr_foreach(nodes, index, count, value) {
		const char *action = sp_string(yyjson_obj_get(value, "action"));
		size_t mappings = yyjson_arr_size(
			yyjson_obj_get(value, "subcards"));
		if (registry->vmf && action && !strcmp(action, "vmf.message")) {
			if (mappings >= SP_PORT_LIMIT)
				return sp_fail(diag, "card %zu: too many VMF sub-cards",
					index + 1);
			graph->count += 1 + mappings;
		} else if (registry->lattice && action) {
			const sp_action *card = find_action(registry, action);
			if (registry->lattice->source_action(card)) {
				if (mappings >= SP_PORT_LIMIT)
					return sp_fail(diag,
						"card %zu: too many Lattice output sub-cards",
						index + 1);
				graph->count += mappings;
			}
		}
		if (graph->count > SP_PROJECT_LIMIT)
			return sp_fail(diag, "sub-cards exceed graph card limit");
	}
	if (graph->count) {
		graph->nodes =
			static_cast<node *>(calloc(graph->count, sizeof(node)));
		graph->order = static_cast<node **>(
			calloc(graph->count, sizeof(node *)));
		if (!graph->nodes || !graph->order)
			return sp_fail(diag, "could not allocate cards");
	}
	if (declare_nodes(registry, graph, nodes, diag) != SP_OK)
		return SP_ERROR;
	if (resolve_signatures(graph, diag) != SP_OK ||
	    bind_nodes(graph, diag) != SP_OK) {
		diagnose_retired_output(graph, diag);
		return SP_ERROR;
	}
	if (order_nodes(graph, diag) != SP_OK ||
		assign_domains(graph, diag) != SP_OK ||
		check_source_inputs(graph, diag) != SP_OK)
		return SP_ERROR;
	if (graph->clause && compile_term(graph, diag) != SP_OK)
		return SP_ERROR;
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		for (size_t j = 0; j < card->input_count; ++j) {
			const binding *input = card->in + j;
			if (!input->producer)
				continue;
			size_t port = input->upstream - input->producer->out;
			input->producer->last_consumer[port] = card;
		}
	}
	for (size_t i = 0; i < graph->terminal_count; ++i) {
		const binding *terminal = graph->terminal + i;
		if (!terminal->producer)
			continue;
		size_t port = terminal->upstream - terminal->producer->out;
		terminal->producer->terminal_output[port] = true;
	}
	return SP_OK;
}

static sp_status compile_project_graphs(
	const sp_registry *registry, sp_graph *graph, sp_diagnostic *diag)
{
	sp_project *project = graph->project;
	graph->name = project->entry_name;
	if (compile_cards(registry, graph, project->entry_nodes, diag) != SP_OK)
		return SP_ERROR;
	for (size_t i = 0; i < project->pipeline_count; ++i) {
		sp_pipeline *def = project->pipelines + i;
		for (size_t j = 0; j < def->clause_count; ++j) {
			sp_clause *clause = def->clauses + j;
			auto *body = static_cast<sp_graph *>(
				calloc(1, sizeof(sp_graph)));
			if (!body)
				return sp_fail(
					diag, "could not allocate clause");
			clause->graph = body;
			body->project = project;
			body->definition = def;
			body->clause = clause;
			body->name = def->name;
			body->clause_number = j + 1;
			sp_diagnostic detail = {};
			if (compile_cards(registry, body, clause->nodes,
				    &detail) != SP_OK)
				return sp_fail(diag, "%s clause %zu: %s",
					def->name, j + 1, detail.text);
		}
	}
	return SP_OK;
}

static sp_status prepare_graphs(sp_graph *graph, sp_diagnostic *diag)
{
	const sp_project *project = graph->project;
	for (size_t i = 0; project && i < project->pipeline_count; ++i) {
		const sp_pipeline *def = project->pipelines + i;
		for (size_t j = 0; j < def->clause_count; ++j) {
			sp_diagnostic detail = {};
			if (prepare_nodes(def->clauses[j].graph, &detail) !=
				SP_OK)
				return sp_fail(diag, "%s clause %zu: %s",
					def->name, j + 1, detail.text);
		}
	}
	return prepare_nodes(graph, diag);
}

static bool add_memory(size_t *total, size_t bytes, size_t count = 1)
{
	if (bytes && count > (SIZE_MAX - *total) / bytes)
		return false;
	*total += bytes * count;
	return true;
}

static sp_value_bound input_bound(const sp_graph *graph, const binding *bind)
{
	const char *type = bind->type;
	if (bind->producer) {
		size_t port = bind->upstream - bind->producer->out;
		sp_value_bound bound = bind->producer->output_bounds[port];
		if (bound.bounded)
			return bound;
		type = bind->producer->types[port];
	}
	if (bind->literal.value) {
		type = sp_value_type(bind->literal.value);
		if (!strcmp(type, "text") || !strcmp(type, "octets") ||
			!strcmp(type, "bits"))
			return {true, sp_get_span(bind->literal.value).size};
		if (!strcmp(type, "json")) {
			size_t content = 0;
			const sp_type_memory *memory =
				sp_registry_type_memory(graph->registry, type);
			if (memory && sp_json_content_bound(
					bind->literal.value, &content))
				return {true, memory->size, true, content};
		}
	}
	(void)graph;
	if (!strcmp(type, "bool") || !strcmp(type, "i64") ||
		!strcmp(type, "u64") || !strcmp(type, "f64"))
		return {true, 0};
	return {};
}

static bool buffered_input(const binding *bind)
{
	const node *source = bind->producer;
	if (!source)
		return false;
	size_t port = bind->upstream - source->out;
	return source->buffered_outputs & (UINT64_C(1) << port);
}

struct projection {
	sp_value_bound bound;
	bool buffered;
	bool absent;
};

static sp_value_bound structural_bound(const char *type)
{
	size_t arity = sp_composite_arity(type);
	if (arity)
		return {true, arity * sizeof(sp_value *)};
	if (!strcmp(type, "bool") || !strcmp(type, "u64") ||
	    !strcmp(type, "i64") || !strcmp(type, "f64"))
		return {true, 0};
	char element[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length = 0;
	if (sp_list_type(type, element, sizeof(element), &length) &&
	    length <= SIZE_MAX / sizeof(sp_value *))
		return {true, length * sizeof(sp_value *)};
	return {};
}

static void merge_projection(projection *all, const projection &source)
{
	if (source.absent)
		return;
	if (all->absent) {
		*all = source;
		return;
	}
	all->buffered |= source.buffered;
	all->bound.bounded &= source.bound.bounded;
	all->bound.content_bounded &= source.bound.content_bounded;
	if (all->bound.bytes < source.bound.bytes)
		all->bound.bytes = source.bound.bytes;
	if (all->bound.content_bytes < source.bound.content_bytes)
		all->bound.content_bytes = source.bound.content_bytes;
}

static projection literal_projection(const sp_graph *graph,
	const sp_value *value, const char *path)
{
	if (!value)
		return {{}, false, true};
	if (*path == '*') {
		projection result = {{}, false, true};
		for (size_t i = 0; i < sp_get_count(value); ++i)
			merge_projection(&result, literal_projection(graph,
				sp_get_item(value, i), path + 1));
		return result;
	}
	if (*path)
		return literal_projection(graph,
			sp_get_item(value, *path - '0'), path + 1);
	binding member = {};
	member.literal.value = value;
	member.type = sp_value_type(value);
	sp_value_bound bound = input_bound(graph, &member);
	size_t size;
	if (!bound.bounded && sp_value_inline_size(value, &size))
		bound = {true, size};
	if (!bound.bounded)
		bound = structural_bound(member.type);
	return {bound};
}

static projection bound_at(const sp_graph *graph, const binding *input,
	const char *path)
{
	char adjusted[SP_VALUE_MAX_DEPTH + 1];
	if (input->lift) {
		if (!*path)
			return {{true, sizeof(sp_value *)}};
		++path;
	} else if (input->unwrap) {
		if (strlen(path) + 1 >= sizeof(adjusted))
			return {};
		adjusted[0] = '0';
		strcpy(adjusted + 1, path);
		path = adjusted;
	}
	const char *type = input->type;
	const node *source = input->producer;
	if (source) {
		size_t port = input->upstream - source->out;
		type = source->types[port];
		if (source->raw_types[port]) {
			if (!*path)
				return {{true, sizeof(sp_value *)}};
			type = source->raw_types[port];
			++path;
		}
		if (!*path) {
			sp_value_bound bound = input_bound(graph, input);
			if (!bound.bounded)
				bound = structural_bound(type);
			return {bound, buffered_input(input),
			        !!(source->absent_outputs &
		                 (UINT64_C(1) << port))};
		}
		/* A zero-slot optional can never supply its member. */
		const sp_value_bound &outer = source->output_bounds[port];
		if (outer.bounded && !outer.bytes &&
		    sp_composite_arity(type) == 1)
			return {{}, false, true};
		for (auto *p = source->member_bounds; p; p = p->next)
			if (p->port == port && !strcmp(p->path, path))
				return {p->bound, p->buffered, p->absent};
	} else if (input->literal.value) {
		return literal_projection(graph, input->literal.value, path);
	} else if (!input->variable) {
		return {{}, false, true};
	}
	char member[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	return sp_composite_path(type, path, member) ?
		projection{structural_bound(member)} : projection{};
}

static bool project_bounds(const sp_graph *graph, node *card, size_t port,
	const char *type, char *path, size_t depth)
{
	projection result = {{}, false, true};
	bool mapped = false;
	for (auto *e = card->forwards; e; e = e->next) {
		size_t n = strlen(e->output_path);
		if (e->output != port || strncmp(path, e->output_path, n))
			continue;
		char from[SP_VALUE_MAX_DEPTH + 1];
		size_t prefix = strlen(e->input_path);
		if (prefix + depth - n >= sizeof(from))
			return false;
		memcpy(from, e->input_path, prefix);
		strcpy(from + prefix, path + n);
		merge_projection(&result, bound_at(graph, card->in + e->input,
			from));
		mapped = true;
	}
	if (mapped) {
		if (!result.bound.bounded)
			result.bound = structural_bound(type);
		if (result.absent && !result.bound.bounded)
			result.bound = {true, 0};
		if (!depth) {
			card->forwarded_outputs |= UINT64_C(1) << port;
			if (result.absent)
				card->absent_outputs |= UINT64_C(1) << port;
			if (!card->output_bounds[port].bounded)
				card->output_bounds[port] = result.bound;
			if (result.buffered)
				card->buffered_outputs |= UINT64_C(1) << port;
		} else {
			auto *p = static_cast<path_bound *>(
				malloc(sizeof(path_bound) + depth));
			if (!p)
				return false;
			p->next = card->member_bounds;
			p->bound = result.bound;
			p->port = port;
			p->buffered = result.buffered;
			p->absent = result.absent;
			strcpy(p->path, path);
			card->member_bounds = p;
		}
	}
	char member[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	bool list = sp_item_type(type, member, sizeof(member));
	size_t arity = list ? 1 : sp_composite_arity(type);
	for (size_t i = 0; i < arity; ++i) {
		if (depth + 1 > SP_VALUE_MAX_DEPTH ||
		    (!list && !sp_composite_member(type, i, member,
			    sizeof(member))))
			return false;
		path[depth] = list ? '*' : char('0' + i);
		path[depth + 1] = 0;
		if (!project_bounds(graph, card, port, member, path, depth + 1))
			return false;
		path[depth] = 0;
	}
	return true;
}

static bool byte_type(const char *type)
{
	return !strcmp(type, "text") || !strcmp(type, "octets");
}

static uint64_t buffered_byte_outputs(const node *card)
{
	uint64_t outputs = 0;
	if (!card->buffered_outputs)
		return 0;
	for (size_t j = 0; j < card->action->output_count; ++j)
		if (byte_type(callback_type(card, j)))
			outputs |= UINT64_C(1) << j;
	return outputs & card->buffered_outputs;
}

static bool plan_builtin_forwards(const sp_graph *graph, node *card)
{
	const char *name = card->action->name;
	if (!name)
		return true;
	bool condition = !strcmp(name, "core.condition");
	bool array = !strcmp(name, "array.make");
	if (!array && !condition && strcmp(name, "core.constant") &&
	    strcmp(name, "core.fallback"))
		return true;
	if (condition)
		card->lifetimes.borrowed_inputs = 1;
	for (size_t p = 0; p < card->action->output_count; ++p) {
		for (size_t j = condition ? 1 : 0; j < card->input_count; ++j) {
			auto *e = static_cast<sp_member_forward *>(
				malloc(sizeof(sp_member_forward)));
			if (!e)
				return false;
			*e = {card->forwards, p, j, array ? "*" : "", ""};
			card->forwards = e;
		}
		char path[SP_VALUE_MAX_DEPTH + 1] = {};
		if (!project_bounds(graph, card, p, callback_type(card, p),
		                    path, 0))
			return false;
	}
	return true;
}

static void plan_fixed_array(node *card)
{
	if (card->action->name && !strcmp(card->action->name, "array.length")) {
		card->output_bounds[0] = {true, 0};
		card->builtin_classes[0] = {sp_value_allocation_size(0), 0, 1};
		card->class_outputs = true;
		card->pipeline_owned_outputs = true;
		card->planned_length = true;
		card->lifetimes.fresh_ports[0] = 1;
		card->lifetimes.borrowed_inputs = 1;
		return;
	}
	if (card->kind == MAKE_RECORD_CARD) {
		size_t size = sp_record_storage_size(card->input_count);
		if (!size)
			return;
		card->builtin_classes[0] = {sp_value_storage_size(), 0, 1};
		card->builtin_classes[1] = {size, 0, 1};
		card->class_outputs = true;
		card->pipeline_owned_outputs = true;
		card->planned_record = true;
		return;
	}
	if (card->action != sp_fixed_array_action() &&
	    (!card->action->name || strcmp(card->action->name, "array.make")))
		return;
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t count = 0;
	if (!sp_list_type(card->types[0], item, sizeof(item), &count) ||
		(count != SP_LIST_DYNAMIC && count != card->input_count))
		return;
	card->output_bounds[0] = {true,
		card->input_count * sizeof(const sp_value *)};
	card->builtin_classes[0] = {SP_ALLOCATION_CLASS_OUTPUT, 0, 1};
	card->builtin_classes[1] = {strlen(item) + 1, 1, 0};
	card->class_outputs = true;
	card->pipeline_owned_outputs = true;
	card->planned_array = true;
}

static bool deferred_legacy_action(const sp_action *action);

static bool deferred_binding(const binding *bind, size_t depth)
{
	if (depth > 256)
		return false;
	if (bind->literal.value &&
		!strcmp(sp_value_type(bind->literal.value), "xml"))
		return true;
	const node *source = bind->producer;
	if (!source)
		return false;
	if (deferred_legacy_action(source->action))
		return true;
	for (size_t i = 0; i < source->input_count; ++i)
		if (deferred_binding(source->in + i, depth + 1))
			return true;
	return false;
}

/* References to a wrapper keep its entire subtree alive. A reference to
 * an extracted member only keeps the corresponding subtree alive. */
static bool note_use(node *card, size_t port, const char *path, size_t until)
{
	if (!*path) {
		if (card->live_until[port] < until)
			card->live_until[port] = until;
		if (until == SIZE_MAX)
			card->escaping_outputs |= UINT64_C(1) << port;
		return true;
	}
	for (path_use *use = card->member_uses; use; use = use->next) {
		if (use->port == port && !strcmp(use->path, path)) {
			if (use->until < until)
				use->until = until;
			return true;
		}
	}
	auto *use = static_cast<path_use *>(
		malloc(sizeof(path_use) + strlen(path)));
	if (!use)
		return false;
	use->next = card->member_uses;
	use->port = port;
	use->until = until;
	strcpy(use->path, path);
	card->member_uses = use;
	return true;
}

static bool transfer_use(const binding *input, const char *path,
	const char *suffix, size_t until)
{
	char joined[SP_VALUE_MAX_DEPTH + 1];
	size_t prefix = input->unwrap ? 1 : 0;
	size_t n = strlen(path);
	if (prefix + n + strlen(suffix) >= sizeof(joined))
		return false;
	joined[0] = '0';
	memcpy(joined + prefix, path, n);
	strcpy(joined + prefix + n, suffix);
	const char *wire = joined + (input->lift && *joined);
	node *source = input->producer;
	return note_use(source, input->upstream - source->out, wire, until);
}

static bool plan_member_lifetimes(sp_graph *graph)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		for (size_t p = 0; p < card->action->output_count; ++p) {
			const node *last = card->last_consumer[p];
			size_t end = last ? last->order_index : i;
			note_use(card, p, "", card->terminal_output[p] ?
				SIZE_MAX : end);
		}
	}
	for (size_t i = graph->count; i > 0; --i) {
		node *card = graph->order[i - 1];
		for (size_t j = 0; j < card->input_count; ++j) {
			const binding *input = card->in + j;
			node *source = input->producer;
			if (!source)
				continue;
			bool local = card->kind == NATIVE_CARD &&
				!card->producer && !card->disabled_plan &&
				!(card->action->flags &
				  (SP_SOURCE | SP_STARTUP)) &&
				(!graph->clause || card->needed) &&
				source->domain == card->domain;
			bool tracked = card->lifetimes.borrowed_inputs &
				(UINT64_C(1) << j);
			for (auto *e = card->forwards; local && e;
			     e = e->next) {
				if (e->input != j)
					continue;
				tracked = true;
				size_t p = e->output;
				const char *path = e->output_path;
				size_t n = strlen(path);
				size_t end = card->live_until[p];
				for (auto *u = card->member_uses; u;
				     u = u->next) {
					if (u->port != p)
						continue;
					const char *projected = u->path;
					if (card->raw_types[p])
						++projected;
					size_t m = strlen(projected);
					if (!strncmp(projected, path, m)) {
						if (end < u->until)
							end = u->until;
					} else if (!strncmp(projected, path,
					        n) && !transfer_use(input,
					        e->input_path, projected + n,
					        u->until)) {
						return false;
					}
				}
				if (!transfer_use(input, e->input_path, "",
				                  end))
					return false;
			}
			if (!local || !tracked)
				note_use(source, input->upstream - source->out,
					"", SIZE_MAX);
		}
		/* Opaque fresh composites may own their members' storage as
		 * part of the same class. Without provenance, keep the class
		 * alive through the latest extraction of any such member. */
		for (auto *u = card->member_uses; u; u = u->next) {
			bool forwarded = false;
			const char *path = u->path + !!card->raw_types[u->port];
			for (auto *e = card->forwards; e; e = e->next)
				if (e->output == u->port && !strncmp(path,
				    e->output_path, strlen(e->output_path)))
					forwarded = true;
			if (!forwarded)
				note_use(card, u->port, "", u->until);
		}
	}
	return true;
}

static sp_status plan_graph_memory(sp_graph *graph, size_t buffer_capacity,
	sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		sp_plan_memory plan =
			sp_registry_memory_plan(graph->registry, card->action);
		if (!plan) {
			if (!plan_builtin_forwards(graph, card))
				return sp_fail(diag,
					"%s: could not plan forwarding",
					card->id);
			plan_fixed_array(card);
			continue;
		}
		const char *input_types[SP_PORT_LIMIT];
		sp_value_bound inputs[SP_PORT_LIMIT] = {};
		const char *output_types[SP_PORT_LIMIT];
		sp_buffer_plan buffer_plan = {};
		buffer_plan.capacity = buffer_capacity;
		buffer_plan.input_count = card->input_count;
		buffer_plan.classes = sp_registry_allocation_classes(
			graph->registry, card->action,
			&buffer_plan.class_count);
		buffer_plan.class_sizes = card->class_sizes;
		buffer_plan.output_count = card->action->output_count;
		for (size_t j = 0; j < card->input_count; ++j) {
			const binding *input = card->in + j;
			projection info = bound_at(graph, input, "");
			if (info.buffered)
				buffer_plan.inputs |= UINT64_C(1) << j;
			input_types[j] = input->type;
			inputs[j] = info.bound;
		}
		for (size_t j = 0; j < card->action->output_count; ++j)
			output_types[j] = callback_type(card, j);
		if (card->input_count == 1 && !inputs[0].bounded &&
			!strcmp(card->action->name, "core.cast") &&
			deferred_binding(card->in, 0))
			buffer_plan.capacity = 0;
		size_t size = 2;
		char *settings = card->settings ?
			yyjson_val_write(card->settings, 0, &size) : nullptr;
		if (card->settings && !settings)
			return sp_fail(diag, "could not copy settings");
		sp_diagnostic detail = {};
		buffer_plan.input_types = input_types;
		buffer_plan.output_types = output_types;
		sp_buffer_plan *previous = sp_use_buffer_plan(&buffer_plan);
		sp_status status = plan({settings ? settings : "{}", size},
			input_types, inputs, card->input_count, output_types,
			card->output_bounds, card->action->output_count,
			&card->planned_memory, &detail);
		sp_use_buffer_plan(previous);
		card->forwards = buffer_plan.forwards;
		free(settings);
		if (status != SP_OK)
			return sp_fail(diag, "%s: %s", card->id,
			               *detail.text ? detail.text
			                            : "memory planning failed");
		card->lifetimes = buffer_plan.lifetimes;
		card->buffered_outputs = buffer_plan.outputs;
		if (buffer_plan.invalid)
			return sp_fail(diag, "%s: invalid memory plan declaration",
				card->id);
		if (card->action->name &&
			!strcmp(card->action->name, "core.cast") &&
			card->action->output_count == 1 &&
			!card->output_bounds[0].bounded) {
			if (!deferred_binding(card->in, 0))
				return sp_fail(diag,
				               "%s: cast output requires a "
				               "finite bound",
				               card->id);
			card->disabled_plan = true;
			card->class_outputs = false;
			card->pipeline_owned_outputs = false;
			continue;
		}
		for (size_t j = 0; j < card->action->output_count; ++j) {
			char path[SP_VALUE_MAX_DEPTH + 1] = {};
			if (card->forwards && !project_bounds(graph, card, j,
			        output_types[j], path, 0))
				return sp_fail(diag, "%s: could not plan "
					"forwarded bounds", card->id);
			if (card->forwarded_outputs & (UINT64_C(1) << j))
				continue;
			if ((card->buffered_outputs & (UINT64_C(1) << j)) &&
				(!buffer_capacity ||
				 (card->action->flags & SP_STARTUP) ||
				 (!byte_type(output_types[j]) &&
				  strcmp(output_types[j], "json"))))
				return sp_fail(diag, "%s.%s: buffered output "
					"requires an event-scoped text, octets "
					"or JSON port in a v3 project",
					card->id, card->action->outputs[j].name);
			if (!card->output_bounds[j].bounded)
				return sp_fail(diag,
				               "%s.%s: output type %s "
				               "requires a finite memory bound",
				               card->id,
				               card->action->outputs[j].name,
				               output_types[j]);
			const sp_type_memory *memory = sp_registry_type_memory(
				graph->registry, output_types[j]);
			char element[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			size_t length = 0;
			bool sequence = sp_list_type(output_types[j], element,
				sizeof(element), &length);
			if (!sp_composite_arity(output_types[j]) &&
			    !sp_core_type(output_types[j]) &&
			    !memory && !sequence)
				return sp_fail(diag, "%s.%s: bounded output "
					"type %s is not supported", card->id,
					card->action->outputs[j].name,
					output_types[j]);
			if (memory && !sp_core_type(output_types[j])) {
				if (memory->size > card->output_bounds[j].bytes)
					return sp_fail(
					        diag,
					        "%s.%s: output bound "
					        "is smaller than registered "
					        "type",
					        card->id,
					        card->action->outputs[j].name);
				card->inline_output[j] = true;
				card->inline_size[j] = memory->size;
			}
		}
	}
	if (!plan_member_lifetimes(graph))
		return sp_fail(diag, "could not plan composite lifetimes");
	return SP_OK;
}

struct layout_visit {
	const void *owner;
	char path[SP_VALUE_MAX_DEPTH + 1];
};

struct layout_search {
	const sp_graph *entry;
	node *encoder;
	sp_diagnostic *diag;
	layout_visit *visited;
	size_t count;
	size_t capacity;
};

/* Layouts can cross calls and tail calls. Visit each binding and member
 * once, accumulating the declared alternatives even across recursion.
 */
static bool visit_layout(layout_search *search, const void *owner,
	const char *path, bool *visited)
{
	for (size_t i = 0; i < search->count; ++i) {
		const auto &visit = search->visited[i];
		if (visit.owner == owner && !strcmp(visit.path, path)) {
			*visited = true;
			return true;
		}
	}
	*visited = false;
	if (search->count == search->capacity) {
		if (search->capacity > SIZE_MAX / (2 * sizeof(layout_visit)))
			return false;
		size_t capacity = search->capacity ? 2 * search->capacity : 16;
		auto *visits = static_cast<layout_visit *>(
			realloc(search->visited,
				capacity * sizeof(layout_visit)));
		if (!visits)
			return false;
		search->visited = visits;
		search->capacity = capacity;
	}
	auto &visit = search->visited[search->count++];
	visit.owner = owner;
	strcpy(visit.path, path);
	return true;
}

static bool find_layout(layout_search *search, const sp_graph *graph,
	const binding *input, const char *path);

static bool literal_layout(layout_search *search, const sp_value *value,
	const char *path)
{
	if (!value)
		return true;
	if (*path == '*') {
		for (size_t i = 0; i < sp_get_count(value); ++i) {
			if (!literal_layout(search, sp_get_item(value, i),
					    path + 1))
				return false;
		}
		return true;
	}
	if (*path) {
		const char *type = sp_value_type(value);
		size_t index = *path - '0';
		const auto *record = sp_project_record(search->entry->project,
						       type);
		const sp_value *member = record ? sp_record_item(value, type,
			index) : sp_get_item(value, index);
		return literal_layout(search, member, path + 1);
	}
	const sp_vmf_compiler *vmf = search->entry->registry->vmf;
	if (!strcmp(sp_value_type(value), "payload"))
		value = vmf->payload_layout(value);
	return value && vmf->size_encoder(search->encoder->action, value, {},
		&search->encoder->vmf_encoder, search->diag) == SP_OK;
}

static bool layout_returns(layout_search *search, const sp_pipeline *def,
	const char *path)
{
	bool visited;
	if (!visit_layout(search, def, path, &visited))
		return false;
	if (visited)
		return true;
	for (size_t i = 0; i < def->clause_count; ++i) {
		const sp_clause *clause = def->clauses + i;
		bool ok = clause->tail ?
			layout_returns(search, clause->tail, path) :
			find_layout(search, clause->graph,
				clause->graph->terminal, path);
		if (!ok)
			return false;
	}
	return true;
}

static bool layout_call_arguments(layout_search *search, const sp_graph *graph,
	const sp_pipeline *def, size_t index, const char *path)
{
	for (size_t i = 0; i < graph->count; ++i) {
		const node *call = graph->nodes + i;
		if (call->target != def)
			continue;
		char member[SP_VALUE_MAX_DEPTH + 1];
		const char *argument = path;
		if (call->unwrap_call_argument) {
			if (strlen(path) >= SP_VALUE_MAX_DEPTH)
				return false;
			member[0] = '0';
			strcpy(member + 1, path);
			argument = member;
		}
		if (!find_layout(search, graph, call->in + index, argument))
			return false;
	}
	return !graph->clause || graph->clause->tail != def ||
		find_layout(search, graph, graph->terminal + index, path);
}

static bool layout_variable(layout_search *search, const sp_graph *graph,
	const sp_variable &variable, const char *path)
{
	char member[SP_VALUE_MAX_DEPTH + 1];
	if (variable.origin == SP_VARIABLE_FIELD ||
	    variable.origin == SP_VARIABLE_HEAD) {
		if (strlen(path) >= SP_VALUE_MAX_DEPTH)
			return false;
		member[0] = variable.origin == SP_VARIABLE_FIELD ?
			char('0' + variable.field) : '*';
		strcpy(member + 1, path);
		path = member;
	} else if (variable.origin == SP_VARIABLE_TAIL) {
		if (!*path)
			return false;
		member[0] = '*';
		strcpy(member + 1, path + 1);
		path = member;
	} else if (variable.origin == SP_VARIABLE_DIAGNOSTIC) {
		return false;
	}
	const auto *project = search->entry->project;
	size_t index = variable.argument;
	if (!layout_call_arguments(search, search->entry, graph->definition,
				   index, path))
		return false;
	for (size_t i = 0; i < project->pipeline_count; ++i) {
		const auto &def = project->pipelines[i];
		for (size_t j = 0; j < def.clause_count; ++j)
			if (!layout_call_arguments(search, def.clauses[j].graph,
					graph->definition, index, path))
				return false;
	}
	return true;
}

static bool layout_path_matches(const char *path, const char *prefix)
{
	for (; *prefix; ++prefix, ++path)
		if (!*path ||
		    (*path != *prefix && *path != '*' && *prefix != '*'))
			return false;
	return true;
}

static bool layout_output(layout_search *search, const sp_graph *graph,
	const node *source, size_t port, const char *path)
{
	const sp_vmf_compiler *vmf = graph->registry->vmf;
	if (source->raw_types[port]) {
		if (*path != '0')
			return false;
		++path;
	}
	const char *action = source->action->name;
	if (action && !strcmp(action, "vmf.layout") && !*path) {
		size_t size = 0;
		char *settings = yyjson_val_write(source->settings, 0, &size);
		node *encoder = search->encoder;
		bool ok = settings && vmf->size_encoder(encoder->action,
			nullptr, {settings, size}, &encoder->vmf_encoder,
			search->diag) == SP_OK;
		free(settings);
		return ok;
	}
	if (vmf->payload_takes_layout(source->action) && !*path)
		return find_layout(search, graph, source->in, "");
	if (source->kind == CALL_CARD) {
		if (source->call_mode == SP_CALL_FLAT_MAP &&
		    !source->target->result_optional) {
			char member[SP_VALUE_MAX_DEPTH + 1];
			if (strlen(path) >= SP_VALUE_MAX_DEPTH)
				return false;
			member[0] = '0';
			strcpy(member + 1, path);
			return layout_returns(search, source->target, member);
		}
		if (source->call_mode == SP_CALL_MAP &&
		    source->target->result_optional) {
			if (*path != '0')
				return false;
			++path;
		}
		return layout_returns(search, source->target, path);
	}
	if (source->kind == MAKE_RECORD_CARD && *path >= '0') {
		size_t index = *path - '0';
		return index < source->input_count &&
			find_layout(search, graph, source->in + index,
				    path + 1);
	}
	if (source->kind == GET_RECORD_CARD) {
		char field[SP_VALUE_MAX_DEPTH + 1];
		if (strlen(path) >= SP_VALUE_MAX_DEPTH)
			return false;
		field[0] = char('0' + source->field);
		strcpy(field + 1, path);
		return find_layout(search, graph, source->in, field);
	}
	bool found = source->absent_outputs & (UINT64_C(1) << port);
	for (const auto *forward = source->forwards; forward;
	     forward = forward->next) {
		size_t length = strlen(forward->output_path);
		if (forward->output != port ||
		    !layout_path_matches(path, forward->output_path))
			continue;
		char input[SP_VALUE_MAX_DEPTH + 1];
		size_t prefix = strlen(forward->input_path);
		if (prefix + strlen(path + length) >= sizeof(input))
			return false;
		memcpy(input, forward->input_path, prefix);
		strcpy(input + prefix, path + length);
		if (!find_layout(search, graph, source->in + forward->input,
				 input))
			return false;
		found = true;
	}
	return found;
}

static bool find_layout(layout_search *search, const sp_graph *graph,
	const binding *input, const char *path)
{
	bool visited;
	if (!visit_layout(search, input, path, &visited))
		return false;
	if (visited)
		return true;
	char member[SP_VALUE_MAX_DEPTH + 1];
	if (input->lift) {
		if (*path != '0')
			return false;
		++path;
	} else if (input->unwrap) {
		if (strlen(path) >= SP_VALUE_MAX_DEPTH)
			return false;
		member[0] = '0';
		strcpy(member + 1, path);
		path = member;
	}
	if (input->producer)
		return layout_output(search, graph, input->producer,
			input->upstream - input->producer->out, path);
	if (input->variable)
		return layout_variable(search, graph,
			graph->clause->variables[input->variable - 1], path);
	return literal_layout(search, input->literal.value, path);
}

static sp_status size_vmf_encoders(const sp_graph *entry, sp_graph *graph,
	sp_diagnostic *diag)
{
	const sp_vmf_compiler *vmf = entry->registry->vmf;
	if (!vmf)
		return SP_OK;
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		if (!vmf->is_encoder(card->action))
			continue;
		card->vmf_encoder.header_input = binding_assigned(card->in + 2);
		sp_diagnostic detail = {};
		layout_search search = {entry, card, &detail, nullptr, 0, 0};
		const binding *source = card->in + !binding_assigned(card->in);
		bool known = find_layout(&search, graph, source, "");
		free(search.visited);
		if (!known || !card->vmf_encoder.arena_bytes)
			return sp_fail(diag, "%s: %s", card->id,
				*detail.text ? detail.text :
				"VMF encoder needs a declared layout");
		size_t size = 0;
		char *settings = yyjson_val_write(card->settings, 0, &size);
		sp_status status = settings ? vmf->apply_encoder_plan(
			{settings, size}, entry->buffer_capacity,
			&card->vmf_encoder, card->class_sizes, &detail) :
			sp_fail(&detail, "could not copy VMF settings");
		free(settings);
		if (status != SP_OK)
			return sp_fail(diag, "%s: %s", card->id, detail.text);
	}
	return SP_OK;
}

static bool memory_type_known(const sp_graph *graph, const char *type,
	sp_diagnostic *diag)
{
	if (!graph->project || !graph->project->fixed_lists ||
		sp_core_type(type) || sp_project_record(graph->project, type) ||
		sp_registry_type_memory(graph->registry, type))
		return true;
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length;
	if (sp_list_type(type, item, sizeof(item), &length))
		return memory_type_known(graph, item, diag);
	size_t arity = sp_composite_arity(type);
	if (arity) {
		for (size_t i = 0; i < arity; ++i)
			if (!sp_composite_member(type, i, item, sizeof(item)) ||
			    !memory_type_known(graph, item, diag))
				return false;
		return true;
	}
	sp_fail(diag, "type %s requires v4 memory bounds", type);
	return false;
}

struct flow_budget {
	bool buffered;
	size_t resident;
	size_t scratch;
	size_t queued;
	size_t account_count;
	size_t class_count;
	size_t callback_workspace;
	size_t event_capacity;
	size_t tail_views;
	size_t tail_label_bytes;
	size_t diagnostic_views;
	size_t call_sites;
	size_t records[SP_PROJECT_LIMIT];
	size_t optional_views;
	size_t local_optionals;
};

static bool concurrent_slots(const sp_graph *graph, const flow_budget *budget,
	size_t *slots)
{
	if (budget->event_capacity > SIZE_MAX - 2)
		return false;
	*slots = budget->event_capacity + 2;
	if (graph->clause) {
		if (budget->call_sites == SIZE_MAX ||
			budget->call_sites + 1 > SIZE_MAX / *slots)
			return false;
		*slots *= budget->call_sites + 1;
	}
	return true;
}

static bool reserve_shape(const sp_graph *graph, const char *type,
	flow_budget *budget, size_t *total)
{
	const size_t header = sp_value_storage_size();
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length;
	if (sp_list_type(type, item, sizeof(item), &length)) {
		if (length == SP_LIST_DYNAMIC)
			return false;
		if (length >= SP_LIST_TAIL)
			return sp_memory_reservation(header, 1, total);
		size_t children = 0;
		return sp_memory_reservation(header +
				length * sizeof(const sp_value *), 1, total) &&
			(!length || (reserve_shape(
					     graph, item, budget, &children) &&
				add_memory(total, children, length)));
	}
	if (!strcmp(type, "text") || !strcmp(type, "octets") ||
		!strcmp(type, "bits"))
		return sp_memory_reservation(
			header + SP_VALUE_MAX_BYTES + 1, 1, total);
	size_t arity = sp_composite_arity(type);
	if (arity) {
		if (!sp_memory_reservation(sp_composite_allocation_size(type),
		    1, total))
			return false;
		for (size_t i = 0; i < arity; ++i)
			if (!sp_composite_member(type, i, item, sizeof(item)) ||
			    !reserve_shape(graph, item, budget, total))
				return false;
		return true;
	}
	const sp_record *record =
		sp_project_record(graph->project, type);
	if (!sp_memory_reservation(header, 1, total))
		return false;
	if (record) {
		size_t &cached =
			budget->records[record - graph->project->records];
		if (cached)
			return add_memory(total, cached);
		if (!sp_memory_reservation(sizeof(size_t) +
				record->field_count * sizeof(const sp_value *),
			    1, &cached))
			return false;
		for (size_t i = 0; i < record->field_count; ++i)
			if (!reserve_shape(graph,
				    record->fields[i].type, budget, &cached))
				return false;
		return add_memory(total, cached);
	}
	if (sp_core_type(type))
		return true;
	if (!strcmp(type, "json") ||
		!strcmp(type, "layout") || !strcmp(type, "field") ||
		!strcmp(type, "vmf.control") || !strcmp(type, "payload")) {
		size_t backing = 0;
		if (!sp_backing_memory_required(1, &backing) ||
			!add_memory(total, backing))
			return false;
		if ((!strcmp(type, "field") || !strcmp(type, "vmf.control")) &&
			!sp_memory_reservation(256, 1, total))
			return false;
		/* Payload tables have no finite legacy shape. A producing
		 * action must use fixed classes or forward an existing payload.
		 */
		if (!strcmp(type, "payload"))
			return false;
	}
	const sp_type_memory *memory =
		sp_registry_type_memory(graph->registry, type);
	return !memory || !memory->size ||
		sp_memory_reservation(memory->size, 1, total);
}

static bool forwards_input(const node *card)
{
	if (card->kind == GET_RECORD_CARD)
		return true;
	const char *name = card->action->name;
	return name && (!strcmp(name, "core.constant") ||
		!strcmp(name, "core.condition") ||
		!strcmp(name, "core.fallback") ||
		!strcmp(name, "array.index"));
}

static bool deferred_legacy_action(const sp_action *action)
{
	const char *name = action->name;
	return name && (!strcmp(name, "xml.parse") ||
		!strcmp(name, "xml.xpath") || !strcmp(name, "cot.validate") ||
		!strcmp(name, "cot.normalize") || !strcmp(name, "tak.server") ||
		!strcmp(name, "tak.datagram"));
}

static bool class_allocation_size(const node *card, size_t index,
	const sp_allocation_class *class_info, size_t *size)
{
	if (class_info->size == SP_ALLOCATION_CLASS_PLANNED) {
		*size = card->class_sizes[index];
		return *size != 0;
	}
	if (class_info->size == SP_ALLOCATION_CLASS_PERSISTENT) {
		*size = card->planned_memory.persistent_bytes;
		return *size != 0;
	}
	if (class_info->size == SP_ALLOCATION_CLASS_OUTPUT_MEMORY) {
		*size = card->planned_memory.output_bytes;
		return *size != 0;
	}
	if (class_info->size == SP_ALLOCATION_CLASS_SCRATCH) {
		*size = card->planned_memory.scratch_bytes;
		return *size != 0;
	}
	size_t output = 0;
	if (class_info->size == SP_ALLOCATION_CLASS_OUTPUT) {
		if (card->action->output_count != 1)
			return false;
	} else if (class_info->size >= SP_ALLOCATION_CLASS_OUTPUT_AT(63) &&
		class_info->size <= SP_ALLOCATION_CLASS_OUTPUT_AT(0)) {
		output = SP_ALLOCATION_CLASS_OUTPUT_AT(0) - class_info->size;
	} else {
		*size = class_info->size;
		return true;
	}
	if (output >= card->action->output_count ||
		!card->output_bounds[output].bounded ||
		card->output_bounds[output].bytes == SIZE_MAX)
		return false;
	if ((card->buffered_outputs & (UINT64_C(1) << output)) &&
		byte_type(callback_type(card, output))) {
		*size = sp_buffer_value_allocation_size();
		return true;
	}
	*size = sp_value_allocation_size(card->output_bounds[output].bytes + 1);
	return *size != 0;
}

static bool class_event_count(const node *card,
	const sp_allocation_class *class_info, size_t *count)
{
	*count = class_info->per_event_count;
	if (*count != SP_ALLOCATION_COUNT_OUTPUT_ITEMS)
		return true;
	if (card->action->output_count != 1 ||
		!card->output_bounds[0].bounded ||
		card->output_bounds[0].bytes % sizeof(sp_value *))
		return false;
	*count = card->output_bounds[0].bytes / sizeof(sp_value *);
	return true;
}

static const sp_allocation_class *node_allocation_classes(
	const sp_graph *graph, const node *card, size_t *count)
{
	if (card->planned_array) {
		*count = 2;
		return card->builtin_classes;
	}
	if (card->planned_record) {
		*count = 2;
		return card->builtin_classes;
	}
	if (card->planned_length) {
		*count = 1;
		return card->builtin_classes;
	}
	return sp_registry_allocation_classes(graph->registry, card->action,
		count);
}

/* A returned or forwarded value can survive this graph invocation. A
 * producer's results can also remain in the event queue between polls. */
static bool local_output_class(const node *card, size_t index)
{
	unsigned port = card->lifetimes.fresh_ports[index];
	if (!port || card->producer ||
	    (card->action->flags & (SP_SOURCE | SP_STARTUP)))
		return false;
	--port;
	return !card->terminal_output[port] &&
	       !(card->escaping_outputs & (UINT64_C(1) << port));
}

static bool scratch_class(const node *card, size_t index)
{
	return card->lifetimes.scratch_classes & (UINT32_C(1) << index);
}

static bool plan_class_layout(const node *card, size_t index,
	const sp_allocation_class *info, size_t event_slots,
	sp_memory_class_layout *layout)
{
	size_t per_event = 0;
	layout->count = info->persistent_count;
	if (!layout->count && (scratch_class(card, index) ||
	                       local_output_class(card, index)))
		event_slots = 1;
	return class_event_count(card, info, &per_event) &&
	       class_allocation_size(card, index, info, &layout->size) &&
	       add_memory(&layout->count, per_event, event_slots);
}

static sp_status budget_card(const sp_graph *graph, node *card,
	flow_budget *budget, sp_diagnostic *diag)
{
	const sp_action *action = card->action;
	const bool strict = graph->project && graph->project->fixed_lists;
	const sp_action_memory *memory =
		sp_registry_action_memory(graph->registry, action);
	const bool planned = card->planned_array ||
	                     card->planned_record || card->planned_length ||
	                     (!card->disabled_plan &&
	                      sp_registry_memory_plan(graph->registry, action));
	if (card->kind == NATIVE_CARD && !planned && !card->disabled_plan &&
		!forwards_input(card) && !deferred_legacy_action(action))
		return sp_fail(diag,
		               "%s: action requires a v5 finite memory plan",
		               card->id);
	if (!planned && !card->disabled_plan &&
		sp_registry_action_abi(graph->registry, action) == SP_ABI_V5)
		return sp_fail(diag,
		               "%s: v5 action requires a finite memory plan",
		               card->id);
	if (planned && !card->planned_array &&
		!card->planned_record && !card->planned_length &&
		!sp_registry_class_allocations(graph->registry, action))
		return sp_fail(diag, "%s: v5 actions require class-only pool "
			"allocations", card->id);
	const sp_action_memory fixed_array = {256, 0, 0};
	const sp_action_memory legacy = {
		action->prepare ? SP_VALUE_MAX_BYTES + 4096u : 0, 0, 0};
	const sp_action_memory none = {};
	if (action == sp_fixed_array_action())
		memory = &fixed_array;
	if (!memory && strict && card->kind == NATIVE_CARD && !planned)
		return sp_fail(diag, "%s: %s requires v4 memory bounds",
			card->id, action->name);
	if (!memory)
		memory = planned ? &none : &legacy;
	size_t persistent = memory->persistent_bytes;
	size_t scratch = memory->scratch_bytes;
	size_t outputs = memory->output_bytes;
	size_t account_persistent = persistent;
	if (planned) {
		if (card->planned_memory.persistent_bytes > persistent)
			persistent = card->planned_memory.persistent_bytes;
		if (card->planned_memory.scratch_bytes > scratch)
			scratch = card->planned_memory.scratch_bytes;
		if (card->planned_memory.output_bytes > outputs)
			outputs = card->planned_memory.output_bytes;
		account_persistent = persistent;
		/* A class-only action cannot consume the general arena, and its
		 * class slots are reserved separately below. */
		if (card->planned_array ||
		    card->planned_record || card->planned_length ||
		    sp_registry_class_allocations(graph->registry, action)) {
			persistent = 0;
			account_persistent = 0;
			scratch = 0;
			outputs = 0;
		}
	}
	for (size_t i = 0; i < action->output_count; ++i) {
		const char *type = callback_type(card, i);
		if (!memory_type_known(graph, type, diag))
			return SP_ERROR;
		/* Call results retain values owned by the callee's planned
		 * slots; tail views are accounted for in the clause budget. */
		if (card->class_outputs || card->kind == CALL_CARD ||
		    (card->forwarded_outputs & (UINT64_C(1) << i)) ||
		    forwards_input(card))
			continue;
		if (planned &&
		    (!strcmp(type, "text") || !strcmp(type, "octets") ||
		     !strcmp(type, "bits") || sp_composite_arity(type)))
			return sp_fail(
			        diag,
			        "%s: variable-size output requires fixed "
			        "allocation classes",
			        card->id);
		bool sequence = action->name &&
			!strcmp(action->name, "array.make");
		size_t shape = 0;
		bool valid;
		if (sequence) {
			valid = sp_memory_reservation(sp_value_storage_size() +
				card->input_count * sizeof(const sp_value *),
				1, &shape);
		} else if (card->kind == MAKE_RECORD_CARD) {
			valid = sp_memory_reservation(sp_value_storage_size(),
			                              1, &shape) &&
			        sp_memory_reservation(
			                sizeof(size_t) +
			                        card->input_count *
			                                sizeof(const sp_value
			                                               *),
			                1, &shape);
		} else {
			valid = reserve_shape(graph, type, budget, &shape);
		}
		if (!valid && !strcmp(type, "payload"))
			return sp_fail(diag,
			               "%s: payload output requires fixed "
			               "allocation classes",
			               card->id);
		if (!valid) {
			char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			size_t length = 0;
			if (sp_list_type(type, item, sizeof(item), &length) &&
				length == SP_LIST_DYNAMIC)
				return sp_fail(
				        diag,
				        "%s: dynamic list output requires "
				        "fixed allocation classes",
				        card->id);
		}
		if (!valid)
			return sp_fail(diag, "%s: output memory exceeds limits",
				card->id);
		if (planned) {
			size_t size = sp_value_storage_size();
			size_t declared = 0;
			if (!add_memory(&size, card->output_bounds[i].bytes) ||
				!add_memory(&size, 1) ||
				!sp_memory_reservation(size, 1, &declared))
				return sp_fail(
				        diag,
				        "%s: output memory exceeds limits",
				        card->id);
			if (declared > shape)
				shape = declared;
		}
		if (!add_memory(&outputs, shape))
			return sp_fail(diag, "%s: output memory exceeds limits",
				card->id);
	}
	for (size_t i = 0; i < card->input_count; ++i) {
		const sp_value *literal = card->in[i].literal.value;
		if (literal &&
			!memory_type_known(graph, sp_value_type(literal), diag))
			return SP_ERROR;
		if (literal &&
		    !sp_literal_memory_required(literal, &budget->resident))
			return sp_fail(diag,
			               "%s: literal type %s cannot be placed "
			               "in the pipeline pool",
			               card->id, sp_value_type(literal));
	}
	size_t live_outputs = graph->clause ? budget->call_sites + 1 : 1;
	if (!add_memory(&budget->resident, outputs, live_outputs) ||
		!add_memory(&budget->resident, persistent))
		return sp_fail(
			diag, "%s: flow memory exceeds limits", card->id);
	if (planned) {
		size_t limit = account_persistent;
		size_t count = 1;
		if (card->producer || (action->flags & SP_SOURCE)) {
			if (budget->event_capacity == SIZE_MAX)
				return sp_fail(
				        diag,
				        "%s: memory account exceeds limits",
				        card->id);
			count += budget->event_capacity;
		}
		if (graph->clause) {
			if (budget->call_sites == SIZE_MAX ||
				budget->call_sites + 1 > SIZE_MAX / count)
				return sp_fail(
				        diag,
				        "%s: memory account exceeds limits",
				        card->id);
			count *= budget->call_sites + 1;
		}
		if (!add_memory(&limit, scratch) ||
			!add_memory(&limit, outputs, count) ||
			budget->account_count == SIZE_MAX)
			return sp_fail(diag,
			               "%s: memory account exceeds limits",
			               card->id);
		size_t class_count = 0;
		const sp_allocation_class *classes = node_allocation_classes(
			graph, card, &class_count);
		size_t event_slots = 0;
		if (!concurrent_slots(graph, budget, &event_slots) ||
			class_count > SIZE_MAX - budget->class_count)
			return sp_fail(diag,
			               "%s: allocation classes exceed limits",
			               card->id);
		size_t callback_bytes = 0;
		for (size_t i = 0; i < class_count; ++i) {
			sp_memory_class_layout layout = {};
			size_t reserved = 0;
			if (!plan_class_layout(card, i, classes + i,
			                       event_slots, &layout) ||
			    !sp_memory_reservation(layout.size, layout.count,
			                           &reserved) ||
			    !add_memory(&limit, reserved) ||
			    (!classes[i].persistent_count &&
			     scratch_class(card, i) &&
			     !add_memory(&callback_bytes, reserved)))
				return sp_fail(diag,
				               "%s: allocation class exceeds "
				               "limits", card->id);
		}
		if (callback_bytes > budget->callback_workspace)
			budget->callback_workspace = callback_bytes;
		budget->class_count += class_count;
		card->account_index = ++budget->account_count;
		card->account_limit = limit;
	}
	if (scratch > budget->scratch)
		budget->scratch = scratch;
	if ((card->producer || (action->flags & SP_SOURCE)) &&
		outputs > budget->queued)
		budget->queued = outputs;
	return SP_OK;
}

struct output_slot {
	size_t bytes;
	size_t last_use;
	size_t members;
};

/* After the last consumer returns, prefer the smallest free slot that
 * already fits, or grow the largest available slot. */
static size_t select_output_slot(output_slot *slots, size_t *count,
	size_t start, size_t bytes)
{
	size_t best = *count;
	size_t growth = SIZE_MAX;
	size_t slack = SIZE_MAX;
	for (size_t i = 0; i < *count; ++i) {
		if (slots[i].last_use >= start)
			continue;
		size_t size = slots[i].bytes;
		size_t extra = size < bytes ? bytes - size : 0;
		size_t unused = size > bytes ? size - bytes : 0;
		if (extra < growth || (extra == growth && unused < slack)) {
			best = i;
			growth = extra;
			slack = unused;
		}
	}
	if (best == *count)
		slots[(*count)++] = {};
	return best;
}

struct flow_layout {
	sp_memory_class_layout *classes;
	output_slot *slots;
	size_t next;
	size_t shared_bytes;
};

static bool layout_classes(const sp_graph *graph, const flow_budget *budget,
	flow_layout *plan)
{
	size_t event_slots = 0;
	if (!concurrent_slots(graph, budget, &event_slots))
		return false;
	size_t slot_count = 0;
	for (size_t i = 0; i < graph->count; ++i) {
		const node *card = graph->order[i];
		if (!card->account_index)
			continue;
		size_t count = 0;
		const sp_allocation_class *classes = node_allocation_classes(
			graph, card, &count);
		size_t scratch_offset = 0;
		for (size_t j = 0; j < count; ++j) {
			sp_memory_class_layout *layout =
				plan->classes + plan->next++;
			layout->account_index = card->account_index - 1;
			layout->class_index = j;
			if (!plan_class_layout(card, j, classes + j,
			                       event_slots, layout))
				return false;
			if (!layout->count || classes[j].persistent_count)
				continue;
			size_t bytes = 0;
			if (!sp_memory_reservation(layout->size, layout->count,
			                           &bytes))
				return false;
			if (scratch_class(card, j)) {
				layout->shared_offset_plus_one =
					scratch_offset + 1;
				scratch_offset += bytes;
				continue;
			}
			if (!local_output_class(card, j))
				continue;
			size_t port = card->lifetimes.fresh_ports[j] - 1;
			size_t selected = select_output_slot(plan->slots,
				&slot_count, i, bytes);
			output_slot *slot = plan->slots + selected;
			slot->last_use = card->live_until[port];
			if (bytes > slot->bytes)
				slot->bytes = bytes;
			/* Chain the logical classes until this slot's final
			 * width and offset are known. */
			layout->shared_offset_plus_one = slot->members;
			slot->members = plan->next;
		}
	}
	/* Calls can nest. Each graph gets its own output slots, while all
	 * graphs share the prefix reserved for callback scratch. */
	for (size_t i = 0; i < slot_count; ++i) {
		output_slot *slot = plan->slots + i;
		size_t offset = plan->shared_bytes;
		if (!add_memory(&plan->shared_bytes, slot->bytes))
			return false;
		while (slot->members) {
			sp_memory_class_layout *layout =
				plan->classes + slot->members - 1;
			slot->members = layout->shared_offset_plus_one;
			layout->shared_offset_plus_one = offset + 1;
		}
	}
	return true;
}

static bool creates_optional(const binding *bind)
{
	return bind->lift || (bind->may_be_absent &&
		sp_composite_arity(bind->type) == 1);
}

/* Local wrappers need one slot even when the event queue is deep. Queue
 * and call-frame multiplicity applies when another activation can retain
 * the wrapper. A forwarded member alone never retains its parent. */
static void budget_optionals(const node *card, flow_budget *budget)
{
	/* Map preserves the inner wrapper even when the callee returns
	 * an absent result through its optional result flag. */
	if (card->call_mode == SP_CALL_MAP && card->target->result_optional)
		++budget->optional_views;
	for (size_t i = 0; i < card->action->output_count; ++i) {
		if (!card->raw_types[i])
			continue;
		if (card->producer || (card->action->flags & SP_SOURCE) ||
		    card->live_until[i] == SIZE_MAX)
			++budget->optional_views;
		else
			++budget->local_optionals;
	}
	for (size_t i = 0; i < card->input_count; ++i) {
		if (!creates_optional(card->in + i))
			continue;
		bool local = card->lifetimes.borrowed_inputs &
			(UINT64_C(1) << i);
		bool whole = false;
		for (const auto *e = card->forwards; e; e = e->next) {
			if (e->input == i) {
				local = true;
				whole |= !*e->input_path;
			}
		}
		if (local && !whole && !card->producer)
			++budget->local_optionals;
		else
			++budget->optional_views;
	}
}

static sp_status budget_graph(const sp_graph *graph, flow_budget *budget,
	sp_diagnostic *diag)
{
	/* Budget one active tuple per card. A suspended producer may keep
	 * outputs from its ancestors until its descendants finish, so those
	 * domains' active tuples are counted even while execution moves on.
	 */
	for (size_t i = 0; i < graph->count; ++i) {
		const node *card = graph->nodes + i;
		budget_optionals(card, budget);
		free_member_plan(graph->nodes + i);
		budget->buffered |= buffered_byte_outputs(graph->nodes + i) != 0;
		if (budget_card(graph, graph->nodes + i, budget, diag) != SP_OK)
			return SP_ERROR;
	}
	if (!graph->clause)
		return SP_OK;
	for (size_t i = 0; i < graph->terminal_count; ++i) {
		budget->optional_views += creates_optional(graph->terminal + i);
		const sp_value *literal = graph->terminal[i].literal.value;
		if (literal &&
			!memory_type_known(graph, sp_value_type(literal), diag))
			return SP_ERROR;
		if (literal &&
		    !sp_literal_memory_required(literal, &budget->resident))
			return sp_fail(
			        diag,
			        "terminal literal type %s cannot be placed "
			        "in the pipeline pool",
			        sp_value_type(literal));
	}
	for (size_t i = 0; i < graph->clause->variable_count; ++i) {
		const sp_variable *var = graph->clause->variables + i;
		if (var->origin == SP_VARIABLE_TAIL) {
			if (budget->tail_views == SIZE_MAX)
				return sp_fail(diag, "too many tail views");
			char element[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			size_t count;
			if (!sp_list_type(var->type, element, sizeof(element),
			                  &count))
				return sp_fail(diag, "invalid tail view type");
			size_t length = strlen(var->type);
			if (count == SP_LIST_TAIL || count == SP_LIST_DYNAMIC) {
				size_t digits = 1;
				for (size_t n = SIZE_MAX; n >= 10; n /= 10)
					++digits;
				length = strlen(element) + digits + 2;
				if (length > SP_TYPE_EXPRESSION_MAX_BYTES)
					length = SP_TYPE_EXPRESSION_MAX_BYTES;
			}
			if (length > SP_TYPE_MAX_BYTES &&
			    budget->tail_label_bytes < length + 1)
				budget->tail_label_bytes = length + 1;
			++budget->tail_views;
			continue;
		}
		if (var->origin == SP_VARIABLE_DIAGNOSTIC) {
			if (budget->diagnostic_views == SIZE_MAX)
				return sp_fail(diag,
				               "too many diagnostic views");
			++budget->diagnostic_views;
		}
	}
	return SP_OK;
}

static void initialize_accounts(const sp_graph *graph, sp_memory_pool *pool)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->nodes + i;
		if (card->account_index) {
			card->account = sp_memory_account_at(pool,
				card->account_index - 1, card->account_limit);
			sp_memory_account_allow_buffer(card->account,
				buffered_byte_outputs(card));
			if (card->planned_array ||
				card->planned_record || card->planned_length ||
				sp_registry_class_allocations(
					graph->registry, card->action))
				sp_memory_account_require_classes(
				        card->account);
			sp_memory_account_bind_backing_leases(card->account,
				graph->registry->backing_leases,
				graph->registry->backing_lease_count);
		}
	}
}

static bool count_call_sites(const sp_graph *graph, size_t *count)
{
	for (size_t i = 0; i < graph->count; ++i) {
		if (graph->nodes[i].kind != CALL_CARD)
			continue;
		if (*count == SIZE_MAX - 1)
			return false;
		++*count;
	}
	return true;
}

struct scheduler_shape {
	size_t sources;
	size_t producers;
	size_t frames;
};

static bool scheduler_size(const sp_graph *graph, scheduler_shape *shape)
{
	*shape = {};
	size_t depth = 0;
	for (size_t i = 0; i < graph->count; ++i) {
		const node *card = graph->nodes + i;
		shape->sources += (card->action->flags & SP_SOURCE) != 0;
		shape->producers += card->producer ||
			(card->action->flags & SP_SOURCE);
		if (card->target && card->target->call_depth > depth)
			depth = card->target->call_depth;
	}
	if (depth > SIZE_MAX / 2)
		return false;
	shape->frames = 2 * depth;
	return shape->sources <= SIZE_MAX / sizeof(node *) &&
		shape->producers <= SIZE_MAX / sizeof(producer_context) &&
		shape->frames <= SIZE_MAX / sizeof(call_frame) &&
		graph->event_capacity <= SIZE_MAX / sizeof(queued_event);
}

static bool reserve_scheduler(const sp_graph *graph, size_t *total)
{
	scheduler_shape shape = {};
	return scheduler_size(graph, &shape) &&
	       (!shape.sources ||
	        sp_memory_reservation(shape.sources * sizeof(node *), 1,
	                              total)) &&
	       (!shape.producers ||
	        sp_memory_reservation(shape.producers *
	                                      sizeof(producer_context),
	                              1, total)) &&
	       sp_memory_reservation(graph->event_capacity *
	                                     sizeof(queued_event),
	                             1, total) &&
	       (!shape.frames ||
	        sp_memory_reservation(shape.frames * sizeof(call_frame), 1,
	                              total));
}

static sp_status prepare_scheduler(sp_graph *graph, sp_diagnostic *diag)
{
	scheduler_shape shape = {};
	if (!scheduler_size(graph, &shape))
		return sp_fail(diag, "event scheduler exceeds memory limits");
	if (shape.sources)
		graph->sources = static_cast<node **>(
			sp_allocate_zeroed(shape.sources, sizeof(node *)));
	if (shape.producers)
		graph->producers =
		        static_cast<producer_context *>(sp_allocate_zeroed(
		                shape.producers, sizeof(producer_context)));
	graph->events = static_cast<queued_event *>(sp_allocate_zeroed(
	        graph->event_capacity, sizeof(queued_event)));
	if (shape.frames)
		graph->call_frames = static_cast<call_frame *>(
			sp_allocate_zeroed(shape.frames, sizeof(call_frame)));
	return (!shape.sources || graph->sources) &&
		(!shape.producers || graph->producers) && graph->events &&
		(!shape.frames || graph->call_frames) ? SP_OK :
		sp_fail(diag, "could not allocate event scheduler");
}

static bool framework_slots(size_t views, const flow_budget *budget,
	size_t *slots)
{
	*slots = 0;
	if (!views)
		return true;
	if (budget->event_capacity > SIZE_MAX - 2 ||
		budget->call_sites == SIZE_MAX ||
		!add_memory(slots, views, budget->call_sites + 1) ||
		*slots > SIZE_MAX / (budget->event_capacity + 2))
		return false;
	*slots *= budget->event_capacity + 2;
	return add_memory(slots, *slots);
}

static sp_status reserve_flow_memory(sp_graph *graph, sp_diagnostic *diag)
{
	flow_budget budget = {};
	budget.event_capacity = graph->event_capacity;
	if (!reserve_scheduler(graph, &budget.resident))
		return sp_fail(diag, "event scheduler exceeds memory limits");
	const sp_project *project = graph->project;
	if (!count_call_sites(graph, &budget.call_sites))
		return sp_fail(diag, "too many call sites");
	for (size_t i = 0; project && i < project->pipeline_count; ++i) {
		const sp_pipeline *def = project->pipelines + i;
		for (size_t j = 0; j < def->clause_count; ++j)
			if (!count_call_sites(def->clauses[j].graph,
			                      &budget.call_sites))
				return sp_fail(diag, "too many call sites");
	}
	if (budget_graph(graph, &budget, diag) != SP_OK)
		return SP_ERROR;
	for (size_t i = 0; project && i < project->record_count; ++i) {
		const sp_record *record = project->records + i;
		for (size_t j = 0; j < record->field_count; ++j)
			if (!memory_type_known(graph, record->fields[j].type,
				    diag))
				return SP_ERROR;
	}
	for (size_t i = 0; project && i < project->pipeline_count; ++i) {
		const sp_pipeline *def = project->pipelines + i;
		if (!memory_type_known(graph, def->result_type, diag))
			return SP_ERROR;
		/* Call arguments retain the already-budgeted source values.
		 * Slots for callee outputs cover simultaneous call-site
		 * retention. */
		for (size_t j = 0; j < def->input_count; ++j) {
			const char *type = def->inputs[j].type;
			if (!memory_type_known(graph, type, diag))
				return SP_ERROR;

		}
		for (size_t j = 0; j < def->clause_count; ++j)
			if (budget_graph(def->clauses[j].graph, &budget,
				    diag) != SP_OK)
				return SP_ERROR;
	}
	size_t tail_slots = 0;
	size_t diagnostic_slots = 0;
	size_t framework_bytes = 0;
	size_t tail_account = budget.account_count;
	size_t tail_bytes = sp_value_allocation_size(budget.tail_label_bytes);
	if (!framework_slots(budget.tail_views, &budget, &tail_slots) ||
	    !framework_slots(budget.diagnostic_views, &budget,
	                     &diagnostic_slots) ||
	    !sp_memory_reservation(tail_bytes, tail_slots,
	                           &framework_bytes) ||
	    !sp_memory_reservation(
	            sp_value_allocation_size(sizeof(sp_diagnostic)),
	            diagnostic_slots, &framework_bytes))
		return sp_fail(diag, "call-frame memory exceeds limits");
	if (tail_slots || diagnostic_slots) {
		size_t classes = !!tail_slots + !!diagnostic_slots;
		if (budget.account_count == SIZE_MAX ||
			classes > SIZE_MAX - budget.class_count)
			return sp_fail(diag,
			               "call-frame memory exceeds limits");
		++budget.account_count;
		budget.class_count += classes;
	}
	size_t lift_slots, lift_bytes = 0;
	size_t lift_account = budget.account_count;
	size_t lift_size = sp_composite_allocation_size("optional<bool>");
	if (!framework_slots(budget.optional_views, &budget, &lift_slots) ||
	    !add_memory(&lift_slots, budget.local_optionals) ||
	    !sp_memory_reservation(lift_size, lift_slots, &lift_bytes))
		return sp_fail(diag, "optional storage exceeds memory limits");
	if (lift_slots) {
		++budget.account_count;
		++budget.class_count;
	}
	size_t bytes = budget.resident;
	if (!add_memory(&bytes, budget.queued, graph->event_capacity) ||
		!add_memory(&bytes, budget.scratch) ||
		!sp_memory_reservation(1, 1, &bytes))
		return sp_fail(diag, "flow memory exceeds limits");
	sp_memory_class_layout *layouts =
	        budget.class_count
	                ? static_cast<sp_memory_class_layout *>(
	                          calloc(budget.class_count,
	                                 sizeof(sp_memory_class_layout)))
	                : nullptr;
	if (budget.class_count && !layouts)
		return sp_fail(diag, "could not allocate memory class layout");
	auto *slots = static_cast<output_slot *>(
		calloc(budget.class_count, sizeof(output_slot)));
	flow_layout plan = {layouts, slots, 0, budget.callback_workspace};
	bool valid_layout = (slots || !budget.class_count) &&
		layout_classes(graph, &budget, &plan);
	for (size_t i = 0; project && i < project->pipeline_count; ++i) {
		const sp_pipeline *def = project->pipelines + i;
		for (size_t j = 0; j < def->clause_count; ++j)
			valid_layout = valid_layout && layout_classes(
				def->clauses[j].graph, &budget, &plan);
	}
	free(slots);
	if (!valid_layout) {
		free(layouts);
		return sp_fail(diag, "could not lay out flow memory");
	}
	size_t next = plan.next;
	if (tail_slots)
		layouts[next++] = {tail_account, 0, tail_bytes, tail_slots};
	if (diagnostic_slots)
		layouts[next++] = {
		        tail_account, 1,
		        sp_value_allocation_size(sizeof(sp_diagnostic)),
		        diagnostic_slots};
	if (lift_slots)
		layouts[next++] = {lift_account, 0, lift_size, lift_slots};
	if (next != budget.class_count) {
		free(layouts);
		return sp_fail(diag, "invalid memory class layout");
	}
	if (!budget.buffered)
		graph->buffer_capacity = 0;
	graph->memory = sp_memory_pool_create_classes(bytes,
		budget.account_count, layouts, budget.class_count,
		graph->buffer_capacity);
	free(layouts);
	if (graph->memory) {
		graph->memory_bytes = sp_memory_pool_reserved(graph->memory);
		if (tail_slots || diagnostic_slots) {
			graph->framework_account = sp_memory_account_at(
			        graph->memory, tail_account, framework_bytes);
			sp_memory_account_require_classes(
			        graph->framework_account);
		}
		if (lift_slots) {
			graph->lift_account = sp_memory_account_at(
				graph->memory, lift_account, lift_bytes);
			sp_memory_account_require_classes(graph->lift_account);
		}
		initialize_accounts(graph, graph->memory);
		for (size_t i = 0; project && i < project->pipeline_count;
		     ++i) {
			const sp_pipeline *def = project->pipelines + i;
			for (size_t j = 0; j < def->clause_count; ++j) {
				sp_graph *body = def->clauses[j].graph;
				body->lift_account = graph->lift_account;
				initialize_accounts(body, graph->memory);
			}
		}
	}
	return graph->memory ? SP_OK :
		sp_fail(diag, "could not reserve flow memory");
}

size_t sp_graph_memory_bytes(const sp_graph *graph)
{
	return graph->memory_bytes;
}

size_t sp_graph_buffer_pool_bytes(const sp_graph *graph)
{
	return graph->buffer_capacity;
}

size_t sp_graph_live_allocations(const sp_graph *graph)
{
	return graph ? sp_memory_live_allocations(graph->memory) : 0;
}

static sp_status materialize_literals(sp_graph *graph, sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->nodes + i;
		for (size_t j = 0; j < card->input_count; ++j) {
			result *literal = &card->in[j].literal;
			if (!literal->value)
				continue;
			sp_value *copy =
			        sp_literal_copy_to_current_pool(literal->value);
			if (!copy)
				return sp_fail(
				        diag,
				        "%s: could not materialize literal",
				        card->id);
			sp_value_release(literal->value);
			literal->value = copy;
		}
	}
	for (size_t i = 0; i < graph->terminal_count; ++i) {
		result *literal = &graph->terminal[i].literal;
		if (!literal->value)
			continue;
		sp_value *copy =
		        sp_literal_copy_to_current_pool(literal->value);
		if (!copy)
			return sp_fail(
			        diag, "could not materialize terminal literal");
		sp_value_release(literal->value);
		literal->value = copy;
	}
	return SP_OK;
}

sp_status sp_compile(const sp_registry *registry, const char *data, size_t size,
	sp_graph **out, sp_diagnostic *diag)
{
	*out = nullptr;
	yyjson_read_err error = {};
	yyjson_doc *doc = yyjson_read_opts(
		const_cast<char *>(data), size, 0, nullptr, &error);
	if (!doc)
		return sp_fail(
			diag, "JSON at byte %zu: %s", error.pos, error.msg);
	auto *graph = static_cast<sp_graph *>(calloc(1, sizeof(sp_graph)));
	if (!graph) {
		yyjson_doc_free(doc);
		return sp_fail(diag, "could not allocate flow");
	}
	graph->document = doc;
	yyjson_val *root = yyjson_doc_get_root(doc);
	yyjson_val *capacity = yyjson_obj_get(root, "event_queue_capacity");
	graph->event_capacity = 1;
	if (capacity) {
		uint64_t count = yyjson_get_uint(capacity);
		if (!yyjson_is_uint(capacity) || !count ||
			count > SIZE_MAX / sizeof(queued_event)) {
			sp_graph_destroy(graph);
			return sp_fail(diag, "invalid event_queue_capacity");
		}
		graph->event_capacity = static_cast<size_t>(count);
	}
	const char *format = sp_string(yyjson_obj_get(root, "format"));
	if (format && !strcmp(format, "stream-pipeline/3")) {
		graph->buffer_capacity = 8u * 1024u * 1024u;
		yyjson_val *limit = yyjson_obj_get(root, "buffer_pool_bytes");
		if (limit) {
			uint64_t bytes = yyjson_get_uint(limit);
			if (!yyjson_is_uint(limit) || !bytes ||
				bytes > SIZE_MAX) {
				sp_graph_destroy(graph);
				return sp_fail(diag, "invalid buffer_pool_bytes");
			}
			graph->buffer_capacity = static_cast<size_t>(bytes);
		}
	}
	sp_memory_pool *outer = sp_memory_use(nullptr);
	sp_literal_handlers old_handlers = sp_literal_use_handlers(
		registry->vmf ? registry->vmf->literals :
				sp_literal_handlers{});
	sp_status status;
	if (format && (!strcmp(format, "stream-pipeline/2") ||
			      !strcmp(format, "stream-pipeline/3"))) {
		status = sp_project_build(
			registry, root, &graph->project, diag);
		if (status == SP_OK)
			status = compile_project_graphs(registry, graph, diag);
	} else {
		yyjson_val *nodes = yyjson_obj_get(root, "nodes");
		size_t count = yyjson_arr_size(nodes);
		if (format && !strcmp(format, "stream-pipeline/1") &&
			yyjson_obj_size(root) == 2u + !!capacity &&
			count && count <= 256) {
			status = compile_cards(registry, graph, nodes, diag);
		} else {
			status = sp_fail(diag,
				"expected stream-pipeline/1 with "
				"1–256 cards, stream-pipeline/2, or "
				"stream-pipeline/3");
		}
	}
	if (status == SP_OK)
		status = plan_graph_memory(graph, graph->buffer_capacity, diag);
	if (status == SP_OK && graph->project) {
		for (size_t i = 0; status == SP_OK &&
			i < graph->project->pipeline_count; ++i) {
			const sp_pipeline *pipeline =
				graph->project->pipelines + i;
			for (size_t j = 0; status == SP_OK &&
				j < pipeline->clause_count; ++j)
				status = plan_graph_memory(
					pipeline->clauses[j].graph,
					graph->buffer_capacity, diag);
		}
	}
	if (status == SP_OK)
		status = size_vmf_encoders(graph, graph, diag);
	for (size_t i = 0; status == SP_OK && graph->project &&
	     i < graph->project->pipeline_count; ++i) {
		auto &pipeline = graph->project->pipelines[i];
		for (size_t j = 0; status == SP_OK && j < pipeline.clause_count;
		     ++j)
			status = size_vmf_encoders(graph,
				pipeline.clauses[j].graph, diag);
	}
	if (status == SP_OK)
		status = reserve_flow_memory(graph, diag);
	if (status == SP_OK) {
		sp_memory_pool *previous = sp_memory_use(graph->memory);
		sp_memory_account *previous_account =
		        sp_memory_use_account(nullptr);
		sp_memory_linear previous_linear =
		        sp_memory_begin_linear(graph->memory);
		status = materialize_literals(graph, diag);
		for (size_t i = 0; status == SP_OK && graph->project &&
			i < graph->project->pipeline_count; ++i) {
			sp_pipeline *pipeline = graph->project->pipelines + i;
			for (size_t j = 0; status == SP_OK &&
				j < pipeline->clause_count; ++j)
				status = materialize_literals(
				        pipeline->clauses[j].graph, diag);
		}
		if (status == SP_OK)
			status = prepare_scheduler(graph, diag);
		sp_memory_restore_linear(previous_linear);
		if (status == SP_OK)
			status = prepare_graphs(graph, diag);
		sp_memory_use_account(previous_account);
		sp_memory_use(previous);
	}
	if (status == SP_OK)
		*out = graph;
	else
		sp_graph_destroy(graph);
	sp_literal_use_handlers(old_handlers);
	sp_memory_use(outer);
	return status;
}

sp_status sp_graph_open(sp_graph *graph, sp_diagnostic *diag)
{
	if (graph->state != GRAPH_COMPILED)
		return sp_fail(diag, "flow already opened");
	graph->state = GRAPH_FAILED;
	for (size_t i = 1; i < graph->event_capacity; ++i)
		graph->events[i - 1].next = i + 1;
	graph->free_event = 1;
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->nodes + i;
		if (card->producer || (card->action->flags & SP_SOURCE)) {
			size_t index = graph->producer_count++;
			card->production = graph->producers + index;
			card->production->card = card;
		}
		if (card->action->flags & SP_SOURCE)
			graph->sources[graph->source_count++] = card;
	}
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		if (!card->action->open)
			continue;
		sp_diagnostic detail = {};
		sp_memory_pool *previous = sp_memory_use(graph->memory);
		sp_memory_account *previous_account =
			sp_memory_use_account(card->account);
		sp_status status = card->action->open(card->state, &detail);
		sp_memory_use_account(previous_account);
		sp_memory_use(previous);
		if (status != SP_OK)
			return sp_fail(diag, "%s: %s", card->id,
				*detail.text ? detail.text
					     : "could not open card");
	}
	graph->state = GRAPH_OPEN;
	return SP_OK;
}

static void show(sp_report report, void *user, uint64_t id, const node *card,
	const char *status, const char *diagnostic, const sp_graph *graph)
{
	if (report) {
		sp_outcome outcome = {id, card->id, status, diagnostic,
			card->label, graph->name, graph->clause_number};
		sp_memory_pool *previous = sp_memory_use(nullptr);
		report(user, &outcome);
		sp_memory_use(previous);
	}
}

static bool stop_requested(sp_stopping stop, void *user)
{
	if (!stop)
		return false;
	sp_memory_pool *previous = sp_memory_use(nullptr);
	bool requested = stop(user);
	sp_memory_use(previous);
	return requested;
}

static void fail_outputs(node *card, const sp_diagnostic *diag)
{
	clear_outputs(card);
	card->failed = true;
	card->error = *diag;
	for (size_t i = 0; i < card->action->output_count; ++i)
		card->out[i] = {nullptr, &card->error};
}

struct event_context {
	uint64_t id;
	sp_stopping stop;
	sp_report report;
	void *user;
	call_frame *next_frame;
	producer_context *origin;
	sp_memory_account *framework_account;
	sp_memory_pool *pool;
	sp_diagnostic *critical;
};

static void activate_producer(
	node *card, const sp_value *const *inputs, const event_context *event)
{
	producer_context *child = card->production;
	producer_context *parent = event->origin;
	child->parent = parent;
	child->parent_event = event->id;
	for (size_t i = 0; i < card->input_count; ++i)
		child->inputs[i] = sp_internal_value_retain(inputs[i]);
	if (parent->last_child)
		parent->last_child->sibling = child;
	else
		parent->children = child;
	parent->last_child = child;
}

static const result *resolve_binding(const binding *bind, const call_frame *f)
{
	if (bind->variable)
		return f->vars + bind->variable - 1;
	return bind->upstream ? bind->upstream : &bind->literal;
}

static void consume_failure(
	const sp_graph *graph, const binding *bind, call_frame *f)
{
	if (bind->producer)
		bind->producer->failure_used = true;
	if (bind->variable) {
		const sp_variable *var =
			graph->clause->variables + bind->variable - 1;
		f->consumed[var->argument] = true;
	}
}

static sp_status evaluate_call(const sp_pipeline *def, const result *params,
	const event_context *event, const sp_value **output,
	sp_diagnostic *diag);

static sp_status dispatch_card(const sp_graph *graph, node *card,
	call_frame *frame, const event_context *event)
{
	card->active = graph->clause || !card->event_dependent;
	for (size_t j = 0; j < card->input_count; ++j) {
		const node *producer = card->in[j].producer;
		card->active |= producer && producer->active &&
			(producer->event_dependent || producer->producer);
	}
	if (!card->active)
		return SP_OK;

	const sp_value *inputs[SP_PORT_LIMIT];
	result params[SP_PORT_LIMIT];
	const sp_diagnostic *blocked = nullptr;
	const sp_diagnostic *incoming = nullptr;
	bool absent = false;
	for (size_t j = 0; j < card->input_count; ++j) {
		const binding *bind = card->in + j;
		params[j] = *resolve_binding(bind, frame);
		inputs[j] = params[j].value;
		absent |= bind->mode == SP_REQUIRED_ARGUMENT && !inputs[j] &&
			!bind->lift && sp_composite_arity(bind->type) != 1;
		if (!params[j].diagnostic)
			continue;
		consume_failure(graph, bind, frame);
		incoming = incoming ? incoming : params[j].diagnostic;
		if (bind->mode != SP_OUTCOME_ARGUMENT)
			blocked = blocked ? blocked : params[j].diagnostic;
	}
	if (blocked || (incoming && absent)) {
		fail_outputs(card, blocked ? blocked : incoming);
		show(event->report, event->user, event->id, card, "blocked",
			graph->project ? card->error.text : "an input failed",
			graph);
		return SP_OK;
	}
	if (absent) {
		show(event->report, event->user, event->id, card, "absent",
			"required input absent", graph);
		return SP_OK;
	}
	const sp_value *owned[SP_PORT_LIMIT] = {};
	for (size_t j = 0; j < card->input_count; ++j) {
		if (params[j].diagnostic)
			continue;
		if (!adapt_input(graph, card->in + j, inputs + j, owned + j)) {
			release_inputs(owned, j);
			return sp_fail(event->critical,
				"%s: could not allocate planned Optional",
				card->id);
		}
		params[j].value = inputs[j];
	}
	if (card->producer) {
		activate_producer(card, inputs, event);
		release_inputs(owned, card->input_count);
		return SP_OK;
	}

	sp_diagnostic detail = {};
	sp_status status = SP_OK;
	bool wrap_output = true;
	switch (card->kind) {
	case NATIVE_CARD: {
		sp_memory_account *previous_account =
			sp_memory_use_account(card->account);
		sp_memory_account *previous_callback =
			sp_memory_buffer_callback(card->account);
		status = invoke_action(graph, card, event->id, inputs,
			&detail, event->critical);
		sp_memory_buffer_callback(previous_callback);
		/* Only producers may keep an unfinished value across polls. */
		if (card->buffered_outputs && card->account && card->account ==
			sp_memory_buffer_writer(event->pool)) {
			sp_memory_abort_writer(event->pool, card->account);
			if (status == SP_OK)
				status = sp_fail(&detail,
					"action left a buffer unfinished");
		}
		sp_memory_use_account(previous_account);
		break;
	}
	case CALL_CARD: {
		const sp_value **output = &card->out[0].value;
		if (card->call_mode != SP_CALL_DIRECT) {
			if (card->unwrap_call_argument)
				params[0].value = sp_get_item(inputs[0], 0);
			if (!params[0].value)
				break;
		}
		status = evaluate_call(card->target, params, event, output,
			&detail);
		if (status != SP_OK)
			break;
		if (card->call_mode == SP_CALL_MAP &&
		    card->target->result_optional) {
			const sp_value *inner = *output;
			*output = wrap_optional(graph, card->raw_types[0], inner);
			sp_value_release(inner);
			if (!*output)
				status = sp_fail(&detail, "could not wrap "
					"optional pipeline result");
		}
		/* A typed optional result is already Flat Map's output. */
		if (card->call_mode == SP_CALL_FLAT_MAP &&
		    !card->target->result_optional)
			wrap_output = false;
		break;
	}
	case MAKE_RECORD_CARD: {
		sp_memory_account *previous_account =
			sp_memory_use_account(card->account);
		card->out[0].value = card->planned_record ?
			sp_make_record_class(card->record, inputs, 0, 1) :
			sp_make_record(card->record, inputs);
		sp_memory_use_account(previous_account);
		if (!card->out[0].value)
			status = sp_fail(&detail, "could not construct record");
		break;
	}
	case GET_RECORD_CARD:
		card->out[0].value = sp_internal_value_retain(sp_record_item(
			inputs[0], card->record->type, card->field));
		break;
	}
	if (status == SP_OK && card->kind != NATIVE_CARD)
		status = complete_outputs(graph, card, wrap_output, &detail,
			event->critical);
	release_inputs(owned, card->input_count);
	if (*event->critical->text)
		return SP_ERROR;
	if (card->kind == CALL_CARD && status == SP_END)
		return SP_END;
	if (status != SP_OK) {
		if (!*detail.text)
			sp_fail(&detail, "action failed");
		fail_outputs(card, &detail);
		show(event->report, event->user, event->id, card, "error",
			card->error.text, graph);
		return SP_OK;
	}
	bool emitted = !card->action->output_count;
	for (size_t j = 0; j < card->action->output_count; ++j)
		emitted |= card->out[j].value != nullptr;
	show(event->report, event->user, event->id, card,
		emitted ? "ok" : "absent", detail.text, graph);
	return SP_OK;
}

static sp_status dispatch_cards(
	const sp_graph *graph, call_frame *frame, const event_context *event)
{
	const node *origin = event->origin->card;
	const node *domain =
		origin->action->flags & SP_SOURCE ? nullptr : origin;
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		bool needed = graph->clause ? card->needed
					    : card->domain == domain;
		if ((card->action->flags & (SP_STARTUP | SP_SOURCE)) ||
			!needed)
			continue;
		sp_status status = dispatch_card(graph, card, frame, event);
		if (status != SP_OK)
			return status;
		for (size_t p = 0; p < card->action->output_count; ++p) {
			if (!card->last_consumer[p] &&
			    !card->terminal_output[p]) {
				sp_value_release(card->out[p].value);
				card->out[p].value = nullptr;
			}
		}
		for (size_t j = 0; j < card->input_count; ++j) {
			const binding *input = card->in + j;
			node *producer = input->producer;
			if (!producer || producer->action->flags & SP_STARTUP)
				continue;
			size_t port = input->upstream - producer->out;
			if (producer->last_consumer[port] != card ||
				producer->terminal_output[port])
				continue;
			sp_value_release(producer->out[port].value);
			producer->out[port].value = nullptr;
		}
	}
	return SP_OK;
}

/* A consumed failure is carried by its dependents until they fail, in
 * turn, or a call handles it. A failure with no consumer ends a path.
 */
static const sp_diagnostic *terminal_failure(const sp_graph *graph)
{
	for (size_t i = 0; i < graph->count; ++i) {
		const node *card = graph->order[i];
		if (card->failed && !card->failure_used)
			return &card->error;
	}
	return nullptr;
}

static bool pattern_matches(sp_pattern_tag tag, const result *arg)
{
	switch (tag) {
	case SP_MATCH_WILDCARD:
		return true;
	case SP_MATCH_TRUE:
		return sp_get_bool(arg->value);
	case SP_MATCH_FALSE:
		return !sp_get_bool(arg->value);
	case SP_MATCH_EMPTY:
		return sp_get_count(arg->value) == 0;
	case SP_MATCH_CONS:
		return sp_get_count(arg->value) > 0;
	case SP_MATCH_RECORD:
	case SP_MATCH_PRESENT:
		return arg->value != nullptr;
	case SP_MATCH_ABSENT:
		return !arg->value && !arg->diagnostic;
	case SP_MATCH_FAILED:
		return arg->diagnostic != nullptr;
	}
	return false;
}

static const sp_clause *matched_clause(
	const sp_pipeline *def, const call_frame *f)
{
	for (size_t i = 0; i < def->clause_count; ++i) {
		const sp_clause *clause = def->clauses + i;
		size_t j = 0;
		while (j < def->input_count &&
			pattern_matches(clause->patterns[j].tag, f->args + j))
			++j;
		if (j == def->input_count)
			return clause;
	}
	return nullptr;
}

static bool bind_variables(const sp_clause *clause, call_frame *f,
	sp_memory_account *framework_account)
{
	for (size_t i = 0; i < clause->variable_count; ++i) {
		const sp_variable *var = clause->variables + i;
		const result *arg = f->args + var->argument;
		result *slot = f->vars + i;
		*slot = {};
		switch (var->origin) {
		case SP_VARIABLE_ARGUMENT:
			*slot = *arg;
			break;
		case SP_VARIABLE_HEAD:
			slot->value = sp_get_item(arg->value, 0);
			break;
		case SP_VARIABLE_TAIL:
			{
			sp_memory_account *previous =
			        sp_memory_use_account(framework_account);
			slot->value = sp_array_tail_class(arg->value, 0);
			sp_memory_use_account(previous);
			}
			f->aliases[i] = slot->value;
			if (!slot->value)
				return false;
			break;
		case SP_VARIABLE_FIELD:
			slot->value = sp_record_item(arg->value,
				sp_value_type(arg->value), var->field);
			break;
		case SP_VARIABLE_PRESENT:
			slot->value = arg->value;
			break;
		case SP_VARIABLE_DIAGNOSTIC:
			{
			sp_memory_account *previous =
			        sp_memory_use_account(framework_account);
			slot->value = sp_make_text_class(
			        arg->diagnostic->text,
			        strlen(arg->diagnostic->text), 1);
			sp_memory_use_account(previous);
			}
			f->aliases[i] = slot->value;
			if (!slot->value)
				return false;
			break;
		}
	}
	return true;
}

static void set_argument(call_frame *f, size_t index, const result *arg)
{
	result *slot = f->args + index;
	*slot = {sp_internal_value_retain(arg->value), nullptr};
	if (arg->diagnostic) {
		f->errors[index] = *arg->diagnostic;
		slot->diagnostic = f->errors + index;
	}
}

static void clear_frame(call_frame *f)
{
	for (size_t i = 0; i < SP_PORT_LIMIT; ++i)
		clear_result(f->args + i);
	for (size_t i = 0; i < SP_VARIABLE_LIMIT; ++i) {
		sp_value_release(f->aliases[i]);
		f->aliases[i] = nullptr;
	}
	memset(f->consumed, 0, sizeof(f->consumed));
}

static void clear_body(const sp_graph *graph)
{
	for (size_t j = 0; j < graph->count; ++j)
		if (!(graph->nodes[j].action->flags & SP_STARTUP))
			clear_outputs(graph->nodes + j);
}

static sp_status collect_term(const sp_graph *body, call_frame *f,
	call_frame *next, const sp_value **output, sp_diagnostic *pending,
	sp_diagnostic *diag)
{
	const sp_clause *clause = body->clause;
	const result *returned = nullptr;
	result adapted = {};
	const sp_value *owned = nullptr;
	for (size_t i = 0; i < body->terminal_count; ++i) {
		const binding *bind = body->terminal + i;
		const result *slot = resolve_binding(bind, f);
		if (slot->diagnostic)
			consume_failure(body, bind, f);
		adapted = *slot;
		if (!slot->diagnostic && !adapt_input(body, bind,
			&adapted.value, &owned))
			return sp_fail(diag, "could not wrap clause argument");
		if (clause->tail) {
			set_argument(next, i, &adapted);
			sp_value_release(owned);
			owned = nullptr;
		} else {
			returned = &adapted;
		}
	}
	const sp_diagnostic *failure = terminal_failure(body);
	if (returned && returned->diagnostic)
		failure = returned->diagnostic;
	if (failure) {
		sp_value_release(owned);
		*diag = *failure;
		return SP_ERROR;
	}
	for (size_t i = 0; i < body->definition->input_count; ++i) {
		const result *arg = f->args + i;
		if (!arg->diagnostic || f->consumed[i])
			continue;
		if (clause->patterns[i].tag != SP_MATCH_FAILED) {
			sp_value_release(owned);
			*diag = *arg->diagnostic;
			return SP_ERROR;
		}
		/* Recovery requires a present result, even across tails. */
		if (!*pending->text)
			*pending = *arg->diagnostic;
	}
	if (!returned)
		return SP_IDLE;
	if (returned->value) {
		*output = owned ? owned :
			sp_internal_value_retain(returned->value);
		return SP_OK;
	}
	if (*pending->text) {
		*diag = *pending;
		return SP_ERROR;
	}
	return body->definition->result_optional
		       ? SP_OK
		       : sp_fail(diag, "%s clause %zu: required result absent",
				 body->name, body->clause_number);
}

static sp_status valid_arguments(const sp_pipeline *def, const call_frame *f,
	sp_diagnostic *pending, sp_diagnostic *diag)
{
	bool absent = false;
	for (size_t i = 0; i < def->input_count; ++i) {
		const result *arg = f->args + i;
		const sp_parameter *param = def->inputs + i;
		if (arg->diagnostic && param->mode != SP_OUTCOME_ARGUMENT) {
			*diag = *arg->diagnostic;
			return SP_ERROR;
		}
		absent |= !arg->value && param->mode == SP_REQUIRED_ARGUMENT;
	}
	if (!absent)
		return SP_IDLE;
	for (size_t i = 0; i < def->input_count; ++i)
		if (f->args[i].diagnostic) {
			*diag = *f->args[i].diagnostic;
			return SP_ERROR;
		}
	if (*pending->text) {
		*diag = *pending;
		return SP_ERROR;
	}
	return def->result_optional
		       ? SP_OK
		       : sp_fail(diag, "%s: required argument absent",
				 def->name);
}

static sp_status evaluate_call(const sp_pipeline *def, const result *params,
	const event_context *event, const sp_value **output,
	sp_diagnostic *diag)
{
	call_frame *f = event->next_frame;
	call_frame *next = f + 1;
	event_context nested = *event;
	nested.next_frame = f + 2;
	for (size_t i = 0; i < def->input_count; ++i)
		set_argument(f, i, params + i);

	sp_diagnostic pending = {};
	sp_status status;
	while (true) {
		if (stop_requested(event->stop, event->user)) {
			status = SP_END;
			break;
		}
		status = valid_arguments(def, f, &pending, diag);
		if (status != SP_IDLE)
			break;
		const sp_clause *clause = matched_clause(def, f);
		if (!clause ||
		    !bind_variables(clause, f, event->framework_account)) {
			status = sp_fail(diag,
				"%s: could not bind a matching clause",
				def->name);
			break;
		}
		const sp_graph *body = clause->graph;
		status = dispatch_cards(body, f, &nested);
		if (status == SP_OK)
			status = collect_term(
				body, f, next, output, &pending, diag);
		clear_body(body);
		if (status != SP_IDLE)
			break;
		/* The next arguments own their values and diagnostics by now.
		 * Reuse both scratch frames when advancing within the group.
		 */
		clear_frame(f);
		call_frame *previous = f;
		f = next;
		next = previous;
		def = clause->tail;
	}
	clear_frame(f);
	clear_frame(next);
	return status;
}

static queued_event *event_slot(sp_graph *graph, size_t slot)
{
	return graph->events + slot - 1;
}

static size_t take_event_slot(sp_graph *graph)
{
	size_t slot = graph->free_event;
	if (slot) {
		queued_event *entry = event_slot(graph, slot);
		graph->free_event = entry->next;
		*entry = {};
	}
	return slot;
}

static void return_event_slot(sp_graph *graph, size_t slot)
{
	queued_event *entry = event_slot(graph, slot);
	entry->next = graph->free_event;
	graph->free_event = slot;
}

static void queue_event(
	sp_graph *graph, producer_context *producer, size_t slot)
{
	if (producer->tail)
		event_slot(graph, producer->tail)->next = slot;
	else
		producer->head = slot;
	producer->tail = slot;
}

static size_t dequeue_event(sp_graph *graph, producer_context *producer)
{
	size_t slot = producer->head;
	producer->head = event_slot(graph, slot)->next;
	if (!producer->head)
		producer->tail = 0;
	return slot;
}

static void discard_events(sp_graph *graph, producer_context *producer)
{
	while (producer->head) {
		size_t slot = dequeue_event(graph, producer);
		queued_event *entry = event_slot(graph, slot);
		size_t count = producer->card->action->output_count;
		for (size_t i = 0; i < count; ++i)
			sp_value_release(entry->values[i]);
		return_event_slot(graph, slot);
	}
}

static void reset_producer(producer_context *producer)
{
	node *card = producer->card;
	if (producer->started && card->producer && card->producer->reset) {
		sp_memory_account *previous =
		        sp_memory_use_account(card->account);
		card->producer->reset(card->state);
		sp_memory_use_account(previous);
	}
	for (size_t i = 0; i < card->input_count; ++i)
		sp_value_release(producer->inputs[i]);
	*producer = {};
	producer->card = card;
}

static void clear_production(sp_graph *graph)
{
	for (size_t i = 0; i < graph->producer_count; ++i) {
		producer_context *producer = graph->producers + i;
		discard_events(graph, producer);
		reset_producer(producer);
		if (graph->buffer_capacity)
			sp_memory_abort_writer(graph->memory,
				producer->card->account);
	}
	graph->active_producer = nullptr;
}

struct writer_state {
	sp_graph *graph;
	producer_context *producer;
	size_t reserved;
	bool rejected;
};

static uint64_t permit_serial;

static uint64_t next_permit_serial()
{
	uint64_t previous = __atomic_load_n(&permit_serial, __ATOMIC_RELAXED);
	while (previous != UINT64_MAX) {
		uint64_t next = previous + 1;
		if (__atomic_compare_exchange_n(&permit_serial, &previous, next,
			    true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
			return next;
	}
	return 0;
}

static bool reserve_event(void *context, sp_event_permit *permit)
{
	auto *writer = static_cast<writer_state *>(context);
	sp_graph *graph = writer->graph;
	/* Drain this event and its descendants before admitting another
	 * event that can hold shared bytes. Permits expire at poll return.
	 */
	if (graph->buffer_capacity && writer->reserved &&
		(!writer->producer->parent ||
		 writer->producer->card->buffered_outputs))
		return false;
	size_t slot = take_event_slot(graph);
	if (!slot)
		return false;
	uint64_t serial = next_permit_serial();
	if (!serial) {
		writer->rejected = true;
		return_event_slot(graph, slot);
		return false;
	}
	queued_event *entry = event_slot(graph, slot);
	entry->reserved_next = writer->reserved;
	writer->reserved = slot;
	entry->permit = serial;
	*permit = {slot, serial};
	return true;
}

static sp_status push_event(void *context, sp_event_permit permit,
	const sp_value *const *values, size_t count)
{
	auto *writer = static_cast<writer_state *>(context);
	sp_graph *graph = writer->graph;
	const node *card = writer->producer->card;
	if (!permit.slot || permit.slot > graph->event_capacity ||
		!permit.serial) {
		writer->rejected = true;
		return SP_ERROR;
	}
	queued_event *entry = event_slot(graph, permit.slot);
	if (entry->permit != permit.serial) {
		writer->rejected = true;
		return SP_ERROR;
	}
	if (count != card->action->output_count || (!values && count))
		return sp_fail(&graph->critical,
			"%s: producer returned an incomplete output set",
			card->id);
	for (size_t i = 0; i < count; ++i) {
		const char *type = callback_type(card, i);
		if ((!values[i] && !card->raw_types[i]) ||
			(values[i] &&
			 !sp_matches(type, sp_value_type(values[i]))))
			return sp_fail(&graph->critical,
				"%s: producer output %s requires %s", card->id,
				card->action->outputs[i].name, type);
		if (!within_output_bound(card, i, values[i])) {
			writer->rejected = true;
			return SP_ERROR;
		}
	}
	for (size_t i = 0; i < count; ++i) {
		const sp_value *value =
			card->pipeline_owned_outputs && values[i] ?
			sp_value_copy_to_current_pool(values[i]) :
			sp_internal_value_retain(values[i]);
		if (card->raw_types[i] && (value || !values[i])) {
			entry->values[i] = wrap_optional(graph, card->types[i],
				value);
			sp_value_release(value);
		} else {
			entry->values[i] = value;
		}
		if (!entry->values[i]) {
			for (size_t j = 0; j < i; ++j) {
				sp_value_release(entry->values[j]);
				entry->values[j] = nullptr;
			}
			writer->rejected = true;
			return SP_ERROR;
		}
	}
	entry->permit = 0;
	queue_event(graph, writer->producer, permit.slot);
	return SP_OK;
}

static void release_permits(writer_state *writer)
{
	size_t slot = writer->reserved;
	while (slot) {
		queued_event *entry = event_slot(writer->graph, slot);
		size_t next = entry->reserved_next;
		if (entry->permit) {
			entry->permit = 0;
			return_event_slot(writer->graph, slot);
		}
		slot = next;
	}
}

static sp_status poll_legacy(sp_graph *graph, node *card,
	sp_event_writer *writer, sp_diagnostic *diag)
{
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	sp_status status = invoke_action(graph, card, graph->event_id + 1,
		nullptr, diag, &graph->critical, false);
	if (status == SP_OK) {
		const sp_value *values[SP_PORT_LIMIT];
		size_t count = card->action->output_count;
		for (size_t i = 0; i < count; ++i)
			values[i] = card->out[i].value;
		status = sp_event_push(writer, permit, values, count);
	}
	clear_outputs(card);
	return status;
}

static sp_status poll_producer(sp_graph *graph, producer_context *producer)
{
	node *card = producer->card;
	sp_diagnostic detail = {};
	writer_state state = {graph, producer, 0, false};
	sp_event_writer writer = {&state, reserve_event, push_event};
	sp_memory_account *previous = sp_memory_use_account(card->account);
	sp_memory_account *previous_callback =
		sp_memory_buffer_callback(card->account);
	sp_status status = card->producer ? card->producer->poll(card->state,
		producer->parent_event, !producer->started, producer->inputs,
		card->input_count, &writer, &detail) :
		poll_legacy(graph, card, &writer, &detail);
	sp_memory_buffer_callback(previous_callback);
	sp_memory_use_account(previous);
	producer->started = true;
	release_permits(&state);
	if (*graph->critical.text)
		return SP_ERROR;
	if (graph->buffer_capacity && card->account &&
		status != SP_IDLE && card->account ==
			sp_memory_buffer_writer(graph->memory)) {
		sp_memory_abort_writer(graph->memory, card->account);
		if (status != SP_ERROR)
			status = sp_fail(&detail,
				"producer left a buffer unfinished");
	}
	if (state.rejected || status < SP_OK || status > SP_END ||
		(status == SP_OK && !producer->head) ||
		(status == SP_IDLE && producer->head)) {
		sp_fail(&detail, "invalid producer emission");
		status = SP_ERROR;
	}
	if (status == SP_ERROR) {
		if (graph->buffer_capacity)
			sp_memory_abort_writer(graph->memory, card->account);
		discard_events(graph, producer);
		size_t slot = take_event_slot(graph);
		queued_event *entry = event_slot(graph, slot);
		entry->failed = true;
		entry->error = detail;
		if (!*entry->error.text)
			sp_fail(&entry->error, "producer failed");
		queue_event(graph, producer, slot);
	} else if (*detail.text) {
		for (size_t slot = producer->head; slot;
			slot = event_slot(graph, slot)->next)
			event_slot(graph, slot)->error = detail;
	}
	producer->complete =
		status == SP_END || (status == SP_ERROR && producer->parent);
	return status;
}

static sp_pump_status dispatch_event(sp_graph *graph,
	producer_context *producer, sp_stopping stop, sp_report report,
	void *user, sp_pump_event *event)
{
	node *card = producer->card;
	size_t slot = dequeue_event(graph, producer);
	queued_event *entry = event_slot(graph, slot);
	uint64_t id = ++graph->event_id;
	card->active = true;
	if (entry->failed) {
		fail_outputs(card, &entry->error);
		show(report, user, id, card, "error", card->error.text, graph);
	} else {
		for (size_t i = 0; i < card->action->output_count; ++i)
			card->out[i].value = entry->values[i];
		show(report, user, id, card, "ok", entry->error.text, graph);
	}
	/* The dispatched values now belong to the active graph. Return this
	 * slot so that descendants can publish with an otherwise full queue. */
	return_event_slot(graph, slot);
	event_context context = {
		id, stop, report, user, graph->call_frames, producer,
		graph->framework_account, graph->memory, &graph->critical};
	bool cancelled = dispatch_cards(graph, nullptr, &context) == SP_END;
	bool failed = !cancelled && terminal_failure(graph);
	for (size_t i = 0; i < graph->count; ++i)
		graph->nodes[i].active = false;
	clear_body(graph);
	if (cancelled) {
		clear_production(graph);
		graph->state = GRAPH_CANCELLED;
		return SP_PUMP_CANCELLED;
	}
	if (event)
		*event = {id, failed};
	return SP_PUMP_EVENT;
}

static bool select_root_producer(sp_graph *graph)
{
	for (size_t i = 0; i < graph->source_count; ++i) {
		node *card = graph->sources[graph->source_cursor];
		if (++graph->source_cursor == graph->source_count)
			graph->source_cursor = 0;
		if (card->exhausted)
			continue;
		sp_memory_account *owner = graph->buffer_capacity ?
			sp_memory_buffer_writer(graph->memory) : nullptr;
		if (owner && owner != card->account)
			continue;
		producer_context *producer = card->production;
		poll_producer(graph, producer);
		if (*graph->critical.text)
			return false;
		if (producer->head) {
			graph->active_producer = producer;
			return true;
		}
		if (producer->complete) {
			card->exhausted = true;
			reset_producer(producer);
		}
		if (graph->buffer_capacity &&
			sp_memory_buffer_writer(graph->memory))
			return false;
	}
	return false;
}

static sp_pump_status pump_turn(sp_graph *graph, sp_stopping stop,
	sp_report report, void *user, sp_pump_event *event, sp_diagnostic *diag)
{
	if (stop_requested(stop, user)) {
		clear_production(graph);
		graph->state = GRAPH_CANCELLED;
		return SP_PUMP_CANCELLED;
	}
	if (graph->event_id == UINT64_MAX) {
		clear_production(graph);
		graph->state = GRAPH_FAILED;
		sp_fail(diag, "event IDs exhausted");
		return SP_PUMP_ERROR;
	}
	while (true) {
		if (!graph->active_producer && !select_root_producer(graph)) {
			for (size_t i = 0; i < graph->source_count; ++i)
				if (!graph->sources[i]->exhausted)
					return SP_PUMP_IDLE;
			graph->state = GRAPH_END;
			return SP_PUMP_END;
		}
		producer_context *producer = graph->active_producer;
		/* Dispatch descendants before this event's queued siblings. */
		if (producer->children) {
			producer_context *child = producer->children;
			producer->children = child->sibling;
			if (!producer->children)
				producer->last_child = nullptr;
			graph->active_producer = child;
			continue;
		}
		if (producer->head) {
			if (graph->buffer_capacity && !producer->parent &&
				sp_memory_buffer_draining(graph->memory))
				return SP_PUMP_IDLE;
			return dispatch_event(
				graph, producer, stop, report, user, event);
		}
		if (producer->parent && !producer->complete) {
			if (poll_producer(graph, producer) == SP_IDLE ||
				*graph->critical.text)
				return SP_PUMP_IDLE;
			continue;
		}
		graph->active_producer = producer->parent;
		if (graph->buffer_capacity && !producer->parent)
			sp_memory_buffer_end_root(graph->memory);
		if (producer->complete) {
			if (!producer->parent)
				producer->card->exhausted = true;
			reset_producer(producer);
		}
	}
}

sp_pump_status sp_graph_pump(sp_graph *graph, sp_stopping stop,
	sp_report report, void *user, sp_pump_event *event, sp_diagnostic *diag)
{
	if (event)
		*event = {};
	if (graph->pumping) {
		sp_fail(diag, "flow is already pumping");
		return SP_PUMP_ERROR;
	}
	if (graph->state == GRAPH_END)
		return SP_PUMP_END;
	if (graph->state == GRAPH_CANCELLED)
		return SP_PUMP_CANCELLED;
	if (graph->state != GRAPH_OPEN) {
		if (diag && *graph->critical.text)
			*diag = graph->critical;
		else
			sp_fail(diag, "flow is not open");
		return SP_PUMP_ERROR;
	}
	graph->pumping = true;
	sp_memory_pool *previous = sp_memory_use(graph->memory);
	sp_pump_status status =
		pump_turn(graph, stop, report, user, event, diag);
	if (*graph->critical.text) {
		clear_production(graph);
		graph->state = GRAPH_FAILED;
		status = SP_PUMP_ERROR;
		if (diag)
			*diag = graph->critical;
		if (event)
			*event = {};
	}
	sp_memory_use(previous);
	graph->pumping = false;
	return status;
}

sp_status sp_graph_run(sp_graph *graph, uint64_t maximum, sp_stopping stop,
	sp_report report, void *user, sp_diagnostic *diag)
{
	if (graph->state != GRAPH_OPEN)
		return sp_fail(diag, "flow is not open");
	bool success = true;
	uint64_t count = 0;
	while (!maximum || count < maximum) {
		sp_pump_event event;
		sp_pump_status status =
			sp_graph_pump(graph, stop, report, user, &event, diag);
		if (status == SP_PUMP_EVENT) {
			++count;
			success &= !event.failed;
		} else if (status == SP_PUMP_IDLE) {
			const timespec interval = {0, 5000000};
			nanosleep(&interval, nullptr);
		} else if (status == SP_PUMP_ERROR) {
			return SP_ERROR;
		} else {
			break;
		}
	}
	if (graph->state == GRAPH_OPEN)
		graph->state = GRAPH_END;
	sp_memory_pool *previous = sp_memory_use(graph->memory);
	clear_production(graph);
	sp_memory_use(previous);
	return success ? SP_OK : sp_fail(diag, "one or more cards failed");
}
