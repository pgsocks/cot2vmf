#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct result {
	sp_value value;
	bool failed;
};

struct node;

struct binding {
	const node *producer;
	const result *upstream;
	result literal;
	char type[32];
	bool optional;
};

struct node {
	const sp_action *action;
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
};

struct sp_graph {
	yyjson_doc *document;
	node *nodes;
	node **order;
	size_t count;
	bool opened;
	bool started;
};

static void clear_result(result *slot)
{
	free(const_cast<char *>(slot->value.data));
	slot->value.data = nullptr;
	slot->value.size = 0;
	slot->failed = false;
}

static void clear_outputs(node *card)
{
	for (size_t i = 0; i < card->action->output_count; ++i)
		clear_result(card->out + i);
}

void sp_graph_destroy(sp_graph *graph)
{
	if (!graph)
		return;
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
	}
	yyjson_doc_free(graph->document);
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

static sp_status check_settings(node *card, sp_diagnostic *diag)
{
	size_t seen = 0;
	for (size_t i = 0; i < card->action->setting_count; ++i) {
		const sp_setting *setting = card->action->settings + i;
		yyjson_val *value =
			yyjson_obj_get(card->settings, setting->name);
		if (!value && !setting->required)
			continue;
		if (!sp_literal(setting->type, value))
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

static sp_status declare_nodes(const sp_registry *registry, sp_graph *graph,
	yyjson_val *nodes, sp_diagnostic *diag)
{
	size_t i, count;
	yyjson_val *value;
	bool source = false;
	yyjson_arr_foreach(nodes, i, count, value)
	{
		const char *id = sp_string(yyjson_obj_get(value, "id"));
		const char *name = sp_string(yyjson_obj_get(value, "action"));
		yyjson_val *label_value = yyjson_obj_get(value, "label");
		const char *label = sp_string(label_value);
		yyjson_val *settings = yyjson_obj_get(value, "settings");
		yyjson_val *inputs = yyjson_obj_get(value, "inputs");
		if (!id || !*id || strlen(id) > 63 || find_node(graph, id))
			return sp_fail(
				diag, "card %zu: invalid or duplicate id", i);
		const sp_action *action = find_action(registry, name);
		if (!action)
			return sp_fail(diag, "%s: unknown action %s", id,
				name ? name : "(missing)");
		if (label_value && !valid_label(label))
			return sp_fail(diag,
				"%s: label must contain 1–%u bytes "
				"of text without control characters",
				id, SP_LABEL_LIMIT);
		if ((settings && !yyjson_is_obj(settings)) ||
			(inputs && !yyjson_is_obj(inputs)) ||
			yyjson_obj_size(value) !=
				2u + !!label_value + !!settings + !!inputs)
			return sp_fail(diag, "%s: invalid card properties", id);
		node *card = graph->nodes + i;
		card->id = id;
		card->label = label;
		card->action = action;
		card->settings = settings;
		card->inputs = inputs;
		if (check_settings(card, diag) != SP_OK)
			return SP_ERROR;
		for (size_t j = 0; j < action->output_count; ++j) {
			if (!resolve_type(card, action->outputs[j].type,
				    card->types[j]))
				return sp_fail(
					diag, "%s: invalid type setting", id);
			card->out[j].value.type = card->types[j];
		}
		source |= (action->flags & SP_SOURCE) != 0;
	}
	return source ? SP_OK : sp_fail(diag, "flow needs a source card");
}

static sp_status bind_input(sp_graph *graph, node *card, const sp_port *port,
	const char *name, yyjson_val *value, sp_diagnostic *diag)
{
	if (card->input_count == SP_PORT_LIMIT)
		return sp_fail(diag, "%s: too many inputs", card->id);
	binding *bind = card->in + card->input_count++;
	if (!resolve_type(card, port->type, bind->type))
		return sp_fail(diag, "%s: invalid type setting", card->id);
	bind->optional = (port->flags & SP_OPTIONAL) != 0;
	bind->literal.value.type = bind->type;
	if (!value) {
		if (bind->optional)
			return SP_OK;
		return sp_fail(diag, "%s.%s: required binding", card->id, name);
	}
	yyjson_val *literal = yyjson_obj_get(value, "value");
	if (literal && yyjson_obj_size(value) == 2) {
		const char *type = sp_string(yyjson_obj_get(value, "type"));
		if (!sp_type(type) || !sp_matches(bind->type, type) ||
			!sp_literal(type, literal))
			return sp_fail(diag, "%s.%s: invalid typed literal",
				card->id, name);
		snprintf(bind->type, sizeof(bind->type), "%s", type);
		size_t size;
		char *data = yyjson_val_write(literal, 0, &size);
		if (!data)
			return sp_fail(diag, "could not copy literal");
		bind->literal.value = {bind->type, data, size};
		return SP_OK;
	}
	const char *id = sp_string(yyjson_obj_get(value, "node"));
	const char *output = sp_string(yyjson_obj_get(value, "output"));
	node *producer = find_node(graph, id);
	if (!producer || !output || yyjson_obj_size(value) != 2)
		return sp_fail(diag, "%s.%s: invalid output reference",
			card->id, name);
	for (size_t i = 0; i < producer->action->output_count; ++i) {
		if (strcmp(output, producer->action->outputs[i].name))
			continue;
		const char *type = producer->out[i].value.type;
		if (!sp_matches(bind->type, type))
			return sp_fail(diag, "%s.%s: expected %s, got %s",
				card->id, name, bind->type, type);
		if ((card->action->flags & SP_STARTUP) &&
			!(producer->action->flags & SP_STARTUP))
			return sp_fail(diag, "%s.%s: needs a startup value",
				card->id, name);
		snprintf(bind->type, sizeof(bind->type), "%s", type);
		bind->producer = producer;
		bind->upstream = producer->out + i;
		return SP_OK;
	}
	return sp_fail(diag, "%s.%s: unknown output %s.%s", card->id, name, id,
		output);
}

static sp_status bind_nodes(sp_graph *graph, sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->nodes + i;
		size_t seen = 0;
		for (size_t j = 0; j < card->action->input_count; ++j) {
			const sp_port *port = card->action->inputs + j;
			if (!(port->flags & SP_INDEXED)) {
				yyjson_val *val = yyjson_obj_get(
					card->inputs, port->name);
				seen += val != nullptr;
				if (bind_input(graph, card, port, port->name,
					    val, diag) != SP_OK)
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
				if (bind_input(graph, card, port, name, value,
					    diag) != SP_OK)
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

static sp_status capture(void *context, size_t port, sp_value value)
{
	auto *card = static_cast<node *>(context);
	if (port >= card->action->output_count)
		return SP_ERROR;
	result *slot = card->out + port;
	if (slot->value.data || !value.type || !value.data ||
		!sp_matches(slot->value.type, value.type) ||
		value.size > SP_VALUE_LIMIT)
		return SP_ERROR;
	yyjson_doc *doc = sp_parse(value);
	bool valid = sp_literal(value.type, yyjson_doc_get_root(doc));
	yyjson_doc_free(doc);
	if (!valid)
		return SP_ERROR;
	char *data = static_cast<char *>(malloc(value.size + 1));
	if (!data)
		return SP_ERROR;
	memcpy(data, value.data, value.size);
	data[value.size] = 0;
	slot->value.data = data;
	slot->value.size = value.size;
	return SP_OK;
}

static sp_status prepare_nodes(sp_graph *graph, sp_diagnostic *diag)
{
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		sp_value inputs[SP_PORT_LIMIT];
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
				!bind->optional && !inputs[j].data)
				return sp_fail(diag, "%s: absent startup input",
					card->id);
		}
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
				{"json", data ? data : "{}", size}, inputs,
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
	yyjson_val *root = yyjson_doc_get_root(doc);
	const char *format = sp_string(yyjson_obj_get(root, "format"));
	yyjson_val *nodes = yyjson_obj_get(root, "nodes");
	size_t count = yyjson_arr_size(nodes);
	if (!format || strcmp(format, "stream-pipeline/1") ||
		yyjson_obj_size(root) != 2 || !count || count > 256) {
		yyjson_doc_free(doc);
		return sp_fail(
			diag, "expected stream-pipeline/1 and 1–256 cards");
	}
	auto *graph = static_cast<sp_graph *>(calloc(1, sizeof(sp_graph)));
	if (!graph) {
		yyjson_doc_free(doc);
		return sp_fail(diag, "could not allocate flow");
	}
	graph->document = doc;
	graph->count = count;
	graph->nodes = static_cast<node *>(calloc(count, sizeof(node)));
	graph->order = static_cast<node **>(calloc(count, sizeof(node *)));
	sp_status status = SP_ERROR;
	if (!graph->nodes || !graph->order) {
		sp_fail(diag, "could not allocate cards");
	} else if (declare_nodes(registry, graph, nodes, diag) == SP_OK &&
		   bind_nodes(graph, diag) == SP_OK) {
		if (order_nodes(graph, diag) == SP_OK)
			status = prepare_nodes(graph, diag);
	}
	if (status != SP_OK)
		sp_graph_destroy(graph);
	else
		*out = graph;
	return status;
}

sp_status sp_graph_open(sp_graph *graph, sp_diagnostic *diag)
{
	if (graph->opened || graph->started)
		return sp_fail(diag, "flow already opened");
	graph->started = true;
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
	graph->opened = true;
	return SP_OK;
}

static void show(sp_report report, void *user, uint64_t id, const node *card,
	const char *status, const char *diagnostic)
{
	if (report) {
		sp_outcome outcome = {
			id, card->id, status, diagnostic, card->label};
		report(user, &outcome);
	}
}

static void fail_outputs(node *card)
{
	clear_outputs(card);
	for (size_t i = 0; i < card->action->output_count; ++i)
		card->out[i].failed = true;
}

static bool dispatch(sp_graph *graph, uint64_t id, sp_report report, void *user)
{
	bool success = true;
	for (size_t i = 0; i < graph->count; ++i) {
		node *card = graph->order[i];
		if (card->action->flags & (SP_STARTUP | SP_SOURCE))
			continue;
		sp_value inputs[SP_PORT_LIMIT];
		const char *blocked = nullptr;
		bool absent = false;
		card->active = !card->event_dependent;
		for (size_t j = 0; j < card->input_count; ++j) {
			const binding *bind = card->in + j;
			const result *slot = bind->upstream ? bind->upstream
							    : &bind->literal;
			inputs[j] = slot->value;
			card->active |= bind->producer &&
					bind->producer->active &&
					bind->producer->event_dependent;
			if (slot->failed)
				blocked = "an input failed";
			absent |= !bind->optional && !slot->value.data;
		}
		if (!card->active)
			continue;
		if (blocked) {
			fail_outputs(card);
			show(report, user, id, card, "blocked", blocked);
			continue;
		}
		if (absent) {
			show(report, user, id, card, "absent",
				"required input absent");
			continue;
		}
		sp_diagnostic detail = {};
		if (card->action->invoke(card->state, id, inputs,
			    card->input_count, capture, card,
			    &detail) != SP_OK) {
			fail_outputs(card);
			show(report, user, id, card, "error",
				*detail.text ? detail.text : "action failed");
			success = false;
		} else {
			bool emitted = !card->action->output_count;
			for (size_t j = 0; j < card->action->output_count; ++j)
				emitted |= card->out[j].value.data != nullptr;
			show(report, user, id, card, emitted ? "ok" : "absent",
				detail.text);
		}
	}
	return success;
}

sp_status sp_graph_run(sp_graph *graph, uint64_t maximum, sp_stopping stop,
	sp_report report, void *user, sp_diagnostic *diag)
{
	if (!graph->opened)
		return sp_fail(diag, "flow is not open");
	graph->opened = false;
	uint64_t id = 0;
	bool success = true;
	size_t cursor = 0;
	while ((!maximum || id < maximum) && (!stop || !stop(user))) {
		bool live = false;
		bool emitted = false;
		for (size_t j = 0; j < graph->count; ++j) {
			node *card = graph->nodes + (cursor + j) % graph->count;
			if (!(card->action->flags & SP_SOURCE) ||
				card->exhausted)
				continue;
			sp_diagnostic detail = {};
			sp_status status = card->action->invoke(card->state,
				id + 1, nullptr, 0, capture, card, &detail);
			if (status == SP_END || status == SP_IDLE) {
				clear_outputs(card);
				card->exhausted = status == SP_END;
				live |= !card->exhausted;
				continue;
			}
			++id;
			card->active = true;
			if (status == SP_OK) {
				show(report, user, id, card, "ok", detail.text);
			} else {
				fail_outputs(card);
				show(report, user, id, card, "error",
					*detail.text ? detail.text
						     : "source failed");
				success = false;
			}
			success = dispatch(graph, id, report, user) && success;
			for (size_t k = 0; k < graph->count; ++k) {
				graph->nodes[k].active = false;
				if (!(graph->nodes[k].action->flags &
					    SP_STARTUP))
					clear_outputs(graph->nodes + k);
			}
			cursor = (card - graph->nodes + 1) % graph->count;
			emitted = true;
			break;
		}
		if (!emitted) {
			if (!live)
				break;
			const timespec interval = {0, 5000000};
			nanosleep(&interval, nullptr);
		}
	}
	return success ? SP_OK : sp_fail(diag, "one or more cards failed");
}

char *sp_read_file(const char *path, size_t *size, sp_diagnostic *diag)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		sp_fail(diag, "%s: %s", path, strerror(errno));
		return nullptr;
	}
	struct stat info;
	char *data = nullptr;
	if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size >= 0 &&
		info.st_size <= SP_VALUE_LIMIT) {
		size_t len = info.st_size;
		data = static_cast<char *>(malloc(len + 1));
		size_t offset = 0;
		while (data && offset < len) {
			ssize_t read_size =
				read(fd, data + offset, len - offset);
			if (read_size < 0 && errno == EINTR)
				continue;
			if (read_size <= 0)
				break;
			offset += read_size;
		}
		if (data && offset == len) {
			*size = len;
			data[len] = 0;
		} else {
			free(data);
			data = nullptr;
		}
	}
	close(fd);
	if (!data)
		sp_fail(diag, "%s: could not read bounded regular file", path);
	return data;
}
