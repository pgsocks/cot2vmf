#include "record.h"
#include "vmf_plugin.h"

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

struct node;

struct binding {
	node *producer;
	const result *upstream;
	result literal;
	size_t variable; /* One-based reference to a clause variable. */
	sp_argument_mode mode;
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
	sp_action generated;
	sp_port *generated_inputs;
	sp_port generated_output;
	card_kind kind;
	const sp_pipeline *target;
	const sp_record *record;
	size_t field;
	const char *id;
	const char *label;
	yyjson_val *settings;
	yyjson_val *inputs;
	binding in[SP_PORT_LIMIT];
	result out[SP_PORT_LIMIT];
	char types[SP_PORT_LIMIT][32];
	size_t input_count;
	void *state;
	bool ordered;
	bool active;
	bool event_dependent;
	bool exhausted;
	bool needed;
	bool failed;
	bool failure_used;
	sp_diagnostic error;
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
	size_t count;
	node **sources;
	size_t source_count;
	size_t source_cursor;
	uint64_t event_id;
	graph_state state;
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

void sp_graph_destroy(sp_graph *graph)
{
	if (!graph)
		return;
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
		if (card && card->action->destroy && card->state)
			card->action->destroy(card->state);
	}
	for (size_t i = 0; graph->nodes && i < graph->count; ++i) {
		node *card = graph->nodes + i;
		if (card->action)
			clear_outputs(card);
		for (size_t j = 0; j < card->input_count; ++j)
			clear_result(&card->in[j].literal);
		free(card->generated_inputs);
	}
	for (size_t j = 0; graph->terminal && j < graph->terminal_count; ++j)
		clear_result(&graph->terminal[j].literal);
	free(graph->terminal);
	if (graph->document)
		sp_project_destroy(graph->project);
	yyjson_doc_free(graph->document);
	free(graph->call_frames);
	free(graph->sources);
	free(graph->nodes);
	free(graph->order);
	free(graph);
}

static bool resolve_type(const node *card, const char *type, char out[32])
{
	if (type[0] != '$') {
		snprintf(out, 32, "%s", type);
		return true;
	}
	const char *selected =
		sp_string(yyjson_obj_get(card->settings, "type"));
	if (!sp_type(selected))
		return false;
	int written = snprintf(out, 32, "%s%s", selected, type + 5);
	return written > 0 && written < 32 && sp_type(out);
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
	for (size_t i = 0; i < graph->count && graph->nodes[i].id; ++i)
		if (!strcmp(graph->nodes[i].id, id))
			return graph->nodes + i;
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
	return graph->project ? sp_project_type(graph->project, type)
			      : sp_registry_type(graph->registry, type);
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
	for (size_t i = 0; i < card->target->input_count; ++i) {
		const sp_parameter *param = card->target->inputs + i;
		card->generated_inputs[i] = {param->name, param->type,
			param->mode == SP_REQUIRED_ARGUMENT
				? 0u
				: unsigned(SP_OPTIONAL)};
	}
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
	card->generated_inputs[0] = {"record", type, 0};
	return SP_OK;
}

static sp_status declare_nodes(const sp_registry *registry, sp_graph *graph,
	yyjson_val *nodes, sp_diagnostic *diag)
{
	size_t i, count;
	yyjson_val *value;
	bool source = false;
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
			yyjson_obj_size(value) !=
				2u + !!label_value + !!settings + !!inputs)
			return sp_fail(diag, "%s: invalid card properties", id);
		node *card = graph->nodes + i;
		card->id = id;
		card->label = label;
		card->settings = settings;
		card->inputs = inputs;
		if (graph->project && call_name) {
			if (declare_call(graph, card, call_name, diag) != SP_OK)
				return SP_ERROR;
		} else if (graph->project && name &&
			   (!strcmp(name, "record.make") ||
				   !strcmp(name, "record.get"))) {
			if (declare_record(graph, card, name, diag) != SP_OK)
				return SP_ERROR;
		} else {
			card->action = find_action(registry, name);
			if (!card->action)
				return sp_fail(diag, "%s: unknown action %s",
					id, name ? name : "(missing)");
			if (graph->clause && !sp_callable(card->action))
				return sp_fail(
					diag, "%s: %s is entry-only", id, name);
			if (check_settings(registry, card, diag) != SP_OK)
				return SP_ERROR;
		}
		const sp_action *action = card->action;
		for (size_t j = 0; j < action->output_count; ++j) {
			if (!resolve_type(card, action->outputs[j].type,
				    card->types[j]) ||
				!scope_type(graph, card->types[j]))
				return sp_fail(
					diag, "%s: invalid type setting", id);
		}
		source |= (action->flags & SP_SOURCE) != 0;
	}
	return source || graph->clause
		       ? SP_OK
		       : sp_fail(diag, "flow needs a source card");
}

static sp_status connect_binding(sp_graph *graph, binding *bind,
	const char *expected, const char *card_id, const char *name,
	yyjson_val *value, bool startup, sp_diagnostic *diag)
{
	if (!value) {
		if (bind->mode != SP_REQUIRED_ARGUMENT)
			return SP_OK;
		return sp_fail(diag, "%s.%s: required binding", card_id, name);
	}
	if (graph->project && bind->mode != SP_REQUIRED_ARGUMENT &&
		yyjson_obj_size(value) == 1 &&
		yyjson_is_true(yyjson_obj_get(value, "absent")))
		return SP_OK;
	yyjson_val *literal = yyjson_obj_get(value, "value");
	if (literal && yyjson_obj_size(value) == 2) {
		const char *type = sp_string(yyjson_obj_get(value, "type"));
		if (!scope_type(graph, type) || !sp_matches(expected, type))
			return sp_fail(diag, "%s.%s: invalid typed literal",
				card_id, name);
		sp_diagnostic detail = {};
		bind->literal.value =
			sp_from_json(graph->registry, type, literal, &detail);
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
			if (!sp_matches(expected, variable->type))
				return sp_fail(diag,
					"%s.%s: expected %s, got %s", card_id,
					name, expected, variable->type);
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
	for (size_t i = 0; i < producer->action->output_count; ++i) {
		if (strcmp(output, producer->action->outputs[i].name))
			continue;
		const char *type = producer->types[i];
		if (!sp_matches(expected, type))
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
	bind->mode = card->target ? card->target->inputs[index].mode
		     : (port->flags & SP_OPTIONAL) ? SP_OPTIONAL_ARGUMENT
						   : SP_REQUIRED_ARGUMENT;
	return connect_binding(graph, bind, type, card->id, name, value,
		card->action->flags & SP_STARTUP, diag);
}

static sp_status bind_nodes(sp_graph *graph, sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->nodes + i;
		size_t seen = 0;
		for (size_t j = 0; j < card->action->input_count; ++j) {
			const sp_port *port = card->action->inputs + j;
			char type[32];
			if (!resolve_type(card, port->type, type) ||
				(strcmp(type, "any") &&
					!scope_type(graph, type)))
				return sp_fail(diag, "%s: invalid type setting",
					card->id);
			if (!(port->flags & SP_INDEXED)) {
				yyjson_val *val = yyjson_obj_get(
					card->inputs, port->name);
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
			if (!n && !(port->flags & SP_OPTIONAL))
				return sp_fail(diag, "%s.%s: needs an input",
					card->id, port->name);
		}
		if (seen != yyjson_obj_size(card->inputs))
			return sp_fail(diag,
				"%s: unknown, duplicate, or gapped input",
				card->id);
	}
	return SP_OK;
}

static bool ready(const node *card)
{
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
				graph->order[placed++] = card;
			}
		}
		if (placed == before)
			return sp_fail(
				diag, "flow contains a dependency cycle");
	}
	return SP_OK;
}

static sp_status capture(void *context, size_t port, const sp_value *value)
{
	auto *card = static_cast<node *>(context);
	if (port >= card->action->output_count || card->out[port].value ||
		!sp_matches(card->types[port], sp_value_type(value)))
		return SP_ERROR;
	card->out[port].value = sp_value_retain(value);
	return SP_OK;
}

static sp_status prepare_nodes(sp_graph *graph, sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		const sp_value *inputs[SP_PORT_LIMIT];
		card->event_dependent = card->action->flags & SP_SOURCE;
		for (size_t j = 0; j < card->input_count; ++j) {
			const binding *bind = card->in + j;
			const node *producer = bind->producer;
			card->event_dependent |=
				producer && producer->event_dependent;
			inputs[j] = bind->literal.value;
			if (producer && (producer->action->flags & SP_STARTUP))
				inputs[j] = bind->upstream->value;
			if ((card->action->flags & SP_STARTUP) &&
				bind->mode == SP_REQUIRED_ARGUMENT &&
				!inputs[j])
				return sp_fail(diag, "%s: absent startup input",
					card->id);
		}
		if (!graph->project && sp_vmf_requires_layout(card->action) &&
			!inputs[0])
			return sp_fail(diag, "%s: layout must bind at startup",
				card->id);
		sp_diagnostic detail = {};
		sp_status status = SP_OK;
		if (card->action->prepare) {
			size_t size = 2;
			char *data = card->settings
					     ? yyjson_val_write(
						       card->settings, 0, &size)
					     : nullptr;
			if (card->settings && !data)
				return sp_fail(diag, "could not copy settings");
			status = card->action->prepare(&card->state,
				{data ? data : "{}", size}, inputs,
				card->input_count, &detail);
			free(data);
		}
		if (status == SP_OK && (card->action->flags & SP_STARTUP))
			status = card->action->invoke(card->state, 0, inputs,
				card->input_count, capture, card, &detail);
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

static sp_status compile_cards(const sp_registry *registry, sp_graph *graph,
	yyjson_val *nodes, sp_diagnostic *diag)
{
	graph->registry = registry;
	graph->count = yyjson_arr_size(nodes);
	if (graph->count) {
		graph->nodes =
			static_cast<node *>(calloc(graph->count, sizeof(node)));
		graph->order = static_cast<node **>(
			calloc(graph->count, sizeof(node *)));
		if (!graph->nodes || !graph->order)
			return sp_fail(diag, "could not allocate cards");
	}
	if (declare_nodes(registry, graph, nodes, diag) != SP_OK ||
		bind_nodes(graph, diag) != SP_OK ||
		order_nodes(graph, diag) != SP_OK)
		return SP_ERROR;
	return graph->clause ? compile_term(graph, diag) : SP_OK;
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
	for (size_t i = 0; i < project->pipeline_count; ++i) {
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

sp_status sp_compile(const sp_registry *registry, const char *data, size_t size,
	sp_graph **out, sp_diagnostic *diag)
{
	*out = nullptr;
	if (size > SP_VALUE_LIMIT)
		return sp_fail(diag, "flow exceeds size limit");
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
	const char *format = sp_string(yyjson_obj_get(root, "format"));
	sp_status status;
	if (format && !strcmp(format, "stream-pipeline/2")) {
		status = sp_project_build(
			registry, root, &graph->project, diag);
		if (status == SP_OK)
			status = compile_project_graphs(registry, graph, diag);
	} else {
		yyjson_val *nodes = yyjson_obj_get(root, "nodes");
		size_t count = yyjson_arr_size(nodes);
		if (format && !strcmp(format, "stream-pipeline/1") &&
			yyjson_obj_size(root) == 2 && count && count <= 256) {
			status = compile_cards(registry, graph, nodes, diag);
			if (status == SP_OK)
				status = prepare_nodes(graph, diag);
		} else {
			status = sp_fail(diag,
				"expected stream-pipeline/1 with "
				"1–256 cards or stream-pipeline/2");
		}
	}
	if (status == SP_OK)
		*out = graph;
	else
		sp_graph_destroy(graph);
	return status;
}

sp_status sp_graph_open(sp_graph *graph, sp_diagnostic *diag)
{
	if (graph->state != GRAPH_COMPILED)
		return sp_fail(diag, "flow already opened");
	graph->state = GRAPH_FAILED;
	size_t source_count = 0;
	size_t depth = 0;
	for (size_t i = 0; i < graph->count; ++i) {
		const node *card = graph->nodes + i;
		source_count += (card->action->flags & SP_SOURCE) != 0;
		const sp_pipeline *target = card->target;
		if (target && target->call_depth > depth)
			depth = target->call_depth;
	}
	graph->sources = static_cast<node **>(
		calloc(source_count, sizeof(node *)));
	if (!graph->sources)
		return sp_fail(diag, "could not allocate source list");
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->nodes + i;
		if (card->action->flags & SP_SOURCE)
			graph->sources[graph->source_count++] = card;
	}
	if (depth) {
		graph->call_frames = static_cast<call_frame *>(
			calloc(2 * depth, sizeof(call_frame)));
		if (!graph->call_frames)
			return sp_fail(diag, "could not allocate call frames");
	}
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		if (!card->action->open)
			continue;
		sp_diagnostic detail = {};
		if (card->action->open(card->state, &detail) != SP_OK)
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
		report(user, &outcome);
	}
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
};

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
				producer->event_dependent;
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
		absent |= bind->mode == SP_REQUIRED_ARGUMENT && !inputs[j];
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

	sp_diagnostic detail = {};
	sp_status status = SP_OK;
	switch (card->kind) {
	case NATIVE_CARD:
		status = card->action->invoke(card->state, event->id, inputs,
			card->input_count, capture, card, &detail);
		break;
	case CALL_CARD:
		status = evaluate_call(card->target, params, event,
			&card->out[0].value, &detail);
		if (status == SP_END)
			return SP_END;
		break;
	case MAKE_RECORD_CARD:
		card->out[0].value = sp_make_record(card->record, inputs);
		if (!card->out[0].value)
			status = sp_fail(&detail, "could not construct record");
		break;
	case GET_RECORD_CARD:
		card->out[0].value = sp_value_retain(sp_record_item(
			inputs[0], card->record->type, card->field));
		break;
	}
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
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		if ((card->action->flags & (SP_STARTUP | SP_SOURCE)) ||
			(graph->clause && !card->needed))
			continue;
		if (dispatch_card(graph, card, frame, event) == SP_END)
			return SP_END;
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

static bool bind_variables(const sp_clause *clause, call_frame *f)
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
			slot->value = sp_array_tail(arg->value);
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
			slot->value = sp_make_text(arg->diagnostic->text,
				strlen(arg->diagnostic->text));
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
	*slot = {sp_value_retain(arg->value), nullptr};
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
	for (size_t i = 0; i < body->terminal_count; ++i) {
		const binding *bind = body->terminal + i;
		const result *slot = resolve_binding(bind, f);
		if (slot->diagnostic)
			consume_failure(body, bind, f);
		if (clause->tail)
			set_argument(next, i, slot);
		else
			returned = slot;
	}
	const sp_diagnostic *failure = terminal_failure(body);
	if (returned && returned->diagnostic)
		failure = returned->diagnostic;
	if (failure) {
		*diag = *failure;
		return SP_ERROR;
	}
	for (size_t i = 0; i < body->definition->input_count; ++i) {
		const result *arg = f->args + i;
		if (!arg->diagnostic || f->consumed[i])
			continue;
		if (clause->patterns[i].tag != SP_MATCH_FAILED) {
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
		*output = sp_value_retain(returned->value);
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
		if (event->stop && event->stop(event->user)) {
			status = SP_END;
			break;
		}
		status = valid_arguments(def, f, &pending, diag);
		if (status != SP_IDLE)
			break;
		const sp_clause *clause = matched_clause(def, f);
		if (!clause || !bind_variables(clause, f)) {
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

static sp_pump_status pump_turn(sp_graph *graph, sp_stopping stop,
	sp_report report, void *user, sp_pump_event *event, sp_diagnostic *diag)
{
	if (stop && stop(user)) {
		graph->state = GRAPH_CANCELLED;
		return SP_PUMP_CANCELLED;
	}
	if (graph->event_id == UINT64_MAX) {
		graph->state = GRAPH_FAILED;
		sp_fail(diag, "event IDs exhausted");
		return SP_PUMP_ERROR;
	}
	const uint64_t id = graph->event_id + 1;
	size_t cursor = graph->source_cursor;
	bool live = false;
	for (size_t i = 0; i < graph->source_count; ++i) {
		node *card = graph->sources[cursor];
		if (++cursor == graph->source_count)
			cursor = 0;
		if (card->exhausted)
			continue;
		sp_diagnostic detail = {};
		sp_status status = card->action->invoke(
			card->state, id, nullptr, 0, capture, card, &detail);
		if (status == SP_END || status == SP_IDLE) {
			clear_outputs(card);
			card->exhausted = status == SP_END;
			live |= !card->exhausted;
			continue;
		}
		graph->event_id = id;
		graph->source_cursor = cursor;
		card->active = true;
		if (status == SP_OK) {
			show(report, user, id, card, "ok", detail.text, graph);
		} else {
			if (!*detail.text)
				sp_fail(&detail, "source failed");
			fail_outputs(card, &detail);
			show(report, user, id, card, "error", detail.text,
				graph);
		}
		event_context context = {
			id, stop, report, user, graph->call_frames};
		bool cancelled =
			dispatch_cards(graph, nullptr, &context) == SP_END;
		bool failed = !cancelled && terminal_failure(graph);
		for (size_t j = 0; j < graph->count; ++j)
			graph->nodes[j].active = false;
		clear_body(graph);
		if (cancelled) {
			graph->state = GRAPH_CANCELLED;
			return SP_PUMP_CANCELLED;
		}
		if (event)
			*event = {id, failed};
		return SP_PUMP_EVENT;
	}
	if (live)
		return SP_PUMP_IDLE;
	graph->state = GRAPH_END;
	return SP_PUMP_END;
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
		sp_fail(diag, "flow is not open");
		return SP_PUMP_ERROR;
	}
	graph->pumping = true;
	sp_pump_status status =
		pump_turn(graph, stop, report, user, event, diag);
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
	return success ? SP_OK : sp_fail(diag, "one or more cards failed");
}
