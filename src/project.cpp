#include "composite.h"
#include "project.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool properties(
	yyjson_val *object, const char *const *names, size_t count)
{
	if (!yyjson_is_obj(object) || yyjson_obj_size(object) > count)
		return false;
	unsigned seen = 0;
	size_t i, size;
	yyjson_val *key, *value;
	yyjson_obj_foreach(object, i, size, key, value)
	{
		size_t j = 0;
		while (j < count && !yyjson_equals_str(key, names[j]))
			++j;
		if (j == count || (seen & (1u << j)))
			return false;
		seen |= 1u << j;
	}
	return true;
}

static bool name_ok(const char *name, size_t limit = 63)
{
	static const char initial[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_";
	static const char rest[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopq"
				   "rstuvwxyz_0123456789-";
	if (!name || !*name || !strchr(initial, *name))
		return false;
	size_t length = strlen(name);
	return length <= limit && strspn(name + 1, rest) == length - 1;
}

static const char *text(yyjson_val *object, const char *key)
{
	return sp_string(yyjson_obj_get(object, key));
}

static bool option(yyjson_val *object, const char *key, bool *value)
{
	yyjson_val *item = yyjson_obj_get(object, key);
	if (item && !yyjson_is_bool(item))
		return false;
	*value = yyjson_get_bool(item);
	return true;
}

const sp_pipeline *sp_project_pipeline(
	const sp_project *project, const char *name)
{
	if (!project || !name)
		return nullptr;
	for (size_t i = 0; i < project->pipeline_count; ++i) {
		const sp_pipeline *def = &project->pipelines[i];
		if (def->name && !strcmp(def->name, name))
			return def;
	}
	return nullptr;
}

const sp_record *sp_project_record(const sp_project *project, const char *type)
{
	if (!project || !type)
		return nullptr;
	for (size_t i = 0; i < project->record_count; ++i) {
		const sp_record *record = &project->records[i];
		if (record->name && !strcmp(record->type, type))
			return record;
	}
	return nullptr;
}

const sp_record_field *sp_record_find_field(
	const sp_record *record, const char *name)
{
	if (!record || !name)
		return nullptr;
	for (size_t i = 0; i < record->field_count; ++i) {
		const sp_record_field *field = &record->fields[i];
		if (field->name && !strcmp(field->name, name))
			return field;
	}
	return nullptr;
}

bool sp_project_port_type(const sp_project *project, const char *type)
{
	if (!type || strlen(type) > SP_TYPE_EXPRESSION_MAX_BYTES)
		return false;
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t count = sp_composite_arity(type);
	if (count) {
		for (size_t i = 0; i < count; ++i)
			if (!sp_composite_member(type, i, item, sizeof(item)) ||
			    !sp_project_port_type(project, item))
				return false;
		return true;
	}
	if (sp_item_type(type, item, sizeof(item)))
		return sp_project_port_type(project, item);
	if (!strncmp(type, "record<", 7))
		return sp_project_record(project, type) != nullptr;
	return sp_registry_type(project ? project->registry : nullptr, type);
}

bool sp_project_type(const sp_project *project, const char *type)
{
	return (project->fixed_lists ? sp_fixed_type(type) : sp_type(type)) &&
		sp_project_port_type(project, type);
}

static void close_edges(bool *edges, size_t count)
{
	for (size_t k = 0; k < count; ++k)
		for (size_t i = 0; i < count; ++i) {
			if (!edges[i * count + k])
				continue;
			for (size_t j = 0; j < count; ++j)
				edges[i * count + j] |= edges[k * count + j];
		}
}

static void record_edges(const sp_project *project, const char *type,
	bool *edges)
{
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	if (sp_item_type(type, item, sizeof(item))) {
		record_edges(project, item, edges);
		return;
	}
	for (size_t i = 0; i < sp_composite_arity(type); ++i) {
		if (sp_composite_member(type, i, item, sizeof(item)))
			record_edges(project, item, edges);
	}
	const sp_record *record = sp_project_record(project, type);
	if (record)
		edges[record - project->records] = true;
}

static sp_status check_record_cycles(
	const sp_project *project, sp_diagnostic *diag)
{
	size_t count = project->record_count;
	if (!count)
		return SP_OK;
	auto *edges = static_cast<bool *>(calloc(count * count, sizeof(bool)));
	if (!edges)
		return sp_fail(diag, "could not allocate record dependencies");
	for (size_t i = 0; i < count; ++i) {
		const sp_record *record = &project->records[i];
		for (size_t j = 0; j < record->field_count; ++j)
			record_edges(project, record->fields[j].type,
			             edges + i * count);
	}
	close_edges(edges, count);
	sp_status status = SP_OK;
	for (size_t i = 0; i < count; ++i)
		if (edges[i * count + i]) {
			status = sp_fail(diag,
				"record %s has a recursive schema",
				project->records[i].name);
			break;
		}
	free(edges);
	return status;
}

static sp_status declare_records(
	sp_project *project, yyjson_val *table, sp_diagnostic *diag)
{
	size_t count = yyjson_obj_size(table);
	if (!yyjson_is_obj(table) || count > SP_PROJECT_LIMIT)
		return sp_fail(diag, "expected a records table");
	if (!count)
		return SP_OK;
	project->records =
		static_cast<sp_record *>(calloc(count, sizeof(sp_record)));
	if (!project->records)
		return sp_fail(diag, "could not allocate records");
	project->record_count = count;
	size_t i, size;
	yyjson_val *key, *fields;
	yyjson_obj_foreach(table, i, size, key, fields)
	{
		const char *name = sp_string(key);
		if (!name_ok(name, 20) || !yyjson_is_obj(fields) ||
			yyjson_obj_size(fields) > SP_PORT_LIMIT)
			return sp_fail(diag, "invalid record declaration");
		sp_record *record = &project->records[i];
		int written = snprintf(
			record->type, sizeof(record->type), "record<%s>", name);
		if (written < 0 ||
			static_cast<size_t>(written) > SP_TYPE_MAX_BYTES ||
			sp_project_record(project, record->type))
			return sp_fail(
				diag, "invalid or duplicate record %s", name);
		record->name = name;
	}
	yyjson_obj_foreach(table, i, size, key, fields)
	{
		sp_record *record = &project->records[i];
		size_t fields_count = yyjson_obj_size(fields);
		if (!fields_count)
			continue;
		record->fields = static_cast<sp_record_field *>(
			calloc(fields_count, sizeof(sp_record_field)));
		if (!record->fields)
			return sp_fail(diag, "could not allocate fields");
		record->field_count = fields_count;
		size_t j, total;
		yyjson_val *name_key, *spec;
		yyjson_obj_foreach(fields, j, total, name_key, spec)
		{
			static const char *const keys[] = {"type", "optional"};
			const char *name = sp_string(name_key);
			const char *type = text(spec, "type");
			sp_record_field *field = &record->fields[j];
			if (!name_ok(name) ||
				sp_record_find_field(record, name) ||
				!properties(spec, keys, SP_COUNT(keys)) ||
				!sp_project_type(project, type) ||
				!option(spec, "optional", &field->optional))
				return sp_fail(diag,
					"record %s has invalid fields",
					record->name);
			field->name = name;
			field->type = type;
		}
	}
	return check_record_cycles(project, diag);
}

static size_t find_input(const sp_pipeline *pipeline, const char *name)
{
	if (!name)
		return SIZE_MAX;
	for (size_t i = 0; i < pipeline->input_count; ++i)
		if (pipeline->inputs[i].name &&
			!strcmp(name, pipeline->inputs[i].name))
			return i;
	return SIZE_MAX;
}

static bool argument_mode(yyjson_val *spec, sp_argument_mode *mode)
{
	yyjson_val *item = yyjson_obj_get(spec, "mode");
	if (!item || yyjson_equals_str(item, "required")) {
		*mode = SP_REQUIRED_ARGUMENT;
		return true;
	}
	if (yyjson_equals_str(item, "optional")) {
		*mode = SP_OPTIONAL_ARGUMENT;
		return true;
	}
	if (yyjson_equals_str(item, "outcome")) {
		*mode = SP_OUTCOME_ARGUMENT;
		return true;
	}
	return false;
}

static sp_status declare_inputs(const sp_project *project,
	sp_pipeline *pipeline, yyjson_val *inputs, const char *decreases,
	sp_diagnostic *diag)
{
	if (!yyjson_is_obj(inputs) || yyjson_obj_size(inputs) > SP_PORT_LIMIT)
		return sp_fail(
			diag, "pipeline %s needs named inputs", pipeline->name);
	size_t count = yyjson_obj_size(inputs);
	if (count) {
		pipeline->inputs = static_cast<sp_parameter *>(
			calloc(count, sizeof(sp_parameter)));
		if (!pipeline->inputs)
			return sp_fail(diag, "could not allocate parameters");
		pipeline->input_count = count;
	}
	size_t i, size;
	yyjson_val *key, *spec;
	yyjson_obj_foreach(inputs, i, size, key, spec)
	{
		static const char *const keys[] = {"type", "mode"};
		const char *name = sp_string(key);
		const char *type = text(spec, "type");
		sp_parameter *param = &pipeline->inputs[i];
		char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
		size_t length;
		bool indexed = project->fixed_lists && name && decreases &&
			!strcmp(name, decreases) &&
			sp_list_type(type, item, sizeof(item), &length) &&
			length == SP_LIST_VARIABLE &&
			sp_project_type(project, item);
		if (!name_ok(name) || find_input(pipeline, name) != SIZE_MAX ||
			!properties(spec, keys, SP_COUNT(keys)) ||
			(!indexed && !sp_project_type(project, type)) ||
			!argument_mode(spec, &param->mode))
			return sp_fail(diag, "pipeline %s has invalid inputs",
				pipeline->name);
		param->name = name;
		param->type = type;
	}
	return SP_OK;
}

static sp_status declare_pipelines(
	sp_project *project, yyjson_val *table, sp_diagnostic *diag)
{
	static const char *const keys[] = {
		"inputs", "result", "decreases", "clauses"};
	static const char *const result_keys[] = {"type", "optional"};
	size_t count = yyjson_obj_size(table);
	if (!yyjson_is_obj(table) || count > SP_PROJECT_LIMIT)
		return sp_fail(diag, "expected a pipelines table");
	if (!count)
		return SP_OK;
	project->pipelines =
		static_cast<sp_pipeline *>(calloc(count, sizeof(sp_pipeline)));
	if (!project->pipelines)
		return sp_fail(diag, "could not allocate pipelines");
	project->pipeline_count = count;
	size_t i, size;
	yyjson_val *key, *spec;
	yyjson_obj_foreach(table, i, size, key, spec)
	{
		const char *name = sp_string(key);
		if (!name_ok(name) || sp_project_pipeline(project, name) ||
			!properties(spec, keys, SP_COUNT(keys)))
			return sp_fail(diag, "invalid or duplicate pipeline");
		sp_pipeline *pipeline = &project->pipelines[i];
		pipeline->name = name;
		yyjson_val *decreases = yyjson_obj_get(spec, "decreases");
		if (declare_inputs(project, pipeline,
			    yyjson_obj_get(spec, "inputs"),
			    sp_string(decreases), diag) != SP_OK)
			return SP_ERROR;
		yyjson_val *result = yyjson_obj_get(spec, "result");
		pipeline->result_type = text(result, "type");
		if (!properties(result, result_keys, SP_COUNT(result_keys)) ||
			!sp_project_type(project, pipeline->result_type) ||
			!option(result, "optional", &pipeline->result_optional))
			return sp_fail(diag,
				"pipeline %s has an invalid result", name);

		pipeline->decreases =
			find_input(pipeline, sp_string(decreases));
		if (decreases) {
			char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			if (pipeline->decreases == SIZE_MAX)
				return sp_fail(diag,
					"pipeline %s has unknown decreasing "
					"input",
					name);
			const sp_parameter *input =
				&pipeline->inputs[pipeline->decreases];
			size_t length;
			size_t required = project->fixed_lists ?
				SP_LIST_VARIABLE : SP_LIST_DYNAMIC;
			if (input->mode != SP_REQUIRED_ARGUMENT ||
				!sp_list_type(input->type, item, sizeof(item),
					&length) || length != required)
				return sp_fail(diag,
					"pipeline %s must decrease a required "
					"%s", name, project->fixed_lists ?
						"list of type T[N]" : "array");
		}
	}
	return SP_OK;
}

static bool append_variable(sp_clause *clause, const char *name,
	const char *type, sp_variable_origin origin, size_t argument,
	size_t field)
{
	size_t count = clause->variable_count;
	if (!name_ok(name) || count == SP_VARIABLE_LIMIT)
		return false;
	for (size_t i = 0; i < count; ++i)
		if (!strcmp(name, clause->variables[i].name))
			return false;
	auto *variables = static_cast<sp_variable *>(
		realloc(clause->variables, (count + 1) * sizeof(sp_variable)));
	if (!variables)
		return false;
	clause->variables = variables;
	sp_variable *variable = &variables[count];
	*variable = {name, {}, origin, argument, field};
	snprintf(variable->type, sizeof(variable->type), "%s", type);
	++clause->variable_count;
	return true;
}

static bool alias(sp_clause *clause, yyjson_val *spec, const char *key,
	const char *type, sp_variable_origin origin, size_t argument)
{
	yyjson_val *item = yyjson_obj_get(spec, key);
	return !item || append_variable(clause, sp_string(item), type, origin,
				argument, 0);
}

static bool record_pattern(sp_clause *clause, const sp_record *record,
	yyjson_val *fields, size_t argument)
{
	if (!record || !yyjson_is_obj(fields) ||
		yyjson_obj_size(fields) > record->field_count)
		return false;
	bool seen[SP_PORT_LIMIT] = {};
	size_t i, count;
	yyjson_val *key, *name;
	yyjson_obj_foreach(fields, i, count, key, name)
	{
		const sp_record_field *field =
			sp_record_find_field(record, sp_string(key));
		if (!field)
			return false;
		size_t index = field - record->fields;
		if (seen[index] ||
			!append_variable(clause, sp_string(name), field->type,
				SP_VARIABLE_FIELD, argument, index))
			return false;
		seen[index] = true;
	}
	return true;
}

static bool set_pattern(const sp_project *project, sp_clause *clause,
	const sp_parameter *param, size_t argument, yyjson_val *spec)
{
	static const char *const tag_only[] = {"tag"};
	static const char *const cons_keys[] = {"tag", "head", "tail"};
	static const char *const record_keys[] = {"tag", "fields"};
	static const char *const bound_keys[] = {"tag", "bind"};
	const char *tag = text(spec, "tag");
	if (!tag)
		return false;
	sp_pattern *pattern = &clause->patterns[argument];
	if (!strcmp(tag, "wildcard"))
		return properties(spec, tag_only, SP_COUNT(tag_only));

	if (param->mode != SP_REQUIRED_ARGUMENT) {
		if (!strcmp(tag, "absent")) {
			pattern->tag = SP_MATCH_ABSENT;
			return properties(spec, tag_only, SP_COUNT(tag_only));
		}
		if (!strcmp(tag, "present")) {
			pattern->tag = SP_MATCH_PRESENT;
			return properties(spec, bound_keys,
				       SP_COUNT(bound_keys)) &&
			       alias(clause, spec, "bind", param->type,
				       SP_VARIABLE_PRESENT, argument);
		}
		if (!strcmp(tag, "failed") &&
			param->mode == SP_OUTCOME_ARGUMENT) {
			pattern->tag = SP_MATCH_FAILED;
			return properties(spec, bound_keys,
				       SP_COUNT(bound_keys)) &&
			       alias(clause, spec, "bind", "text",
				       SP_VARIABLE_DIAGNOSTIC, argument);
		}
		return false;
	}

	if (!strcmp(param->type, "bool")) {
		if (!strcmp(tag, "true"))
			pattern->tag = SP_MATCH_TRUE;
		else if (!strcmp(tag, "false"))
			pattern->tag = SP_MATCH_FALSE;
		else
			return false;
		return properties(spec, tag_only, SP_COUNT(tag_only));
	}
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length;
	if (sp_list_type(param->type, item, sizeof(item), &length)) {
		if (!strcmp(tag, "empty")) {
			pattern->tag = SP_MATCH_EMPTY;
			if (length == SP_LIST_VARIABLE && !sp_list_name(
				clause->variables[argument].type, item, 0,
				sizeof(clause->variables[argument].type)))
				return false;
			return properties(spec, tag_only, SP_COUNT(tag_only));
		}
		if (!strcmp(tag, "cons")) {
			if (!length)
				return false;
			size_t tail_count = length == SP_LIST_DYNAMIC ? length :
				length == SP_LIST_VARIABLE ? SP_LIST_TAIL :
				length - 1;
			char tail[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
			if (!sp_list_name(tail, item, tail_count, sizeof(tail)))
				return false;
			pattern->tag = SP_MATCH_CONS;
			pattern->tail = text(spec, "tail");
			return properties(
				       spec, cons_keys, SP_COUNT(cons_keys)) &&
			       alias(clause, spec, "head", item,
				       SP_VARIABLE_HEAD, argument) &&
			       alias(clause, spec, "tail", tail,
				       SP_VARIABLE_TAIL, argument);
		}
		return false;
	}
	if (!strcmp(tag, "record")) {
		pattern->tag = SP_MATCH_RECORD;
		return properties(spec, record_keys, SP_COUNT(record_keys)) &&
		       record_pattern(clause,
			       sp_project_record(project, param->type),
			       yyjson_obj_get(spec, "fields"), argument);
	}
	return false;
}

static sp_status declare_clause(const sp_project *project,
	sp_pipeline *pipeline, size_t index, yyjson_val *spec,
	sp_diagnostic *diag)
{
	static const char *const keys[] = {
		"patterns", "nodes", "return", "tailcall"};
	static const char *const tail_keys[] = {"pipeline", "inputs"};
	sp_clause *clause = &pipeline->clauses[index];
	clause->nodes = yyjson_obj_get(spec, "nodes");
	clause->returned = yyjson_obj_get(spec, "return");
	yyjson_val *tail = yyjson_obj_get(spec, "tailcall");
	yyjson_val *patterns = yyjson_obj_get(spec, "patterns");
	if (!properties(spec, keys, SP_COUNT(keys)) ||
		!yyjson_is_arr(clause->nodes) ||
		yyjson_arr_size(clause->nodes) > SP_PROJECT_LIMIT ||
		(!!tail == !!clause->returned) ||
		(clause->returned && !yyjson_is_obj(clause->returned)) ||
		(patterns && (!yyjson_is_obj(patterns) ||
				     yyjson_obj_size(patterns) >
					     pipeline->input_count)))
		return sp_fail(diag,
			"pipeline %s clause %zu has invalid syntax",
			pipeline->name, index + 1);
	if (tail) {
		clause->tail_name = text(tail, "pipeline");
		clause->tail_inputs = yyjson_obj_get(tail, "inputs");
		clause->tail = sp_project_pipeline(project, clause->tail_name);
		if (!properties(tail, tail_keys, SP_COUNT(tail_keys)) ||
			!clause->tail || !yyjson_is_obj(clause->tail_inputs))
			return sp_fail(diag,
				"pipeline %s clause %zu has invalid tail call",
				pipeline->name, index + 1);
	}
	if (pipeline->input_count) {
		clause->patterns = static_cast<sp_pattern *>(
			calloc(pipeline->input_count, sizeof(sp_pattern)));
		if (!clause->patterns)
			return sp_fail(diag, "could not allocate patterns");
	}
	for (size_t i = 0; i < pipeline->input_count; ++i) {
		const sp_parameter *param = &pipeline->inputs[i];
		if (!append_variable(clause, param->name, param->type,
			    SP_VARIABLE_ARGUMENT, i, 0))
			return sp_fail(
				diag, "could not allocate clause variables");
	}
	bool seen[SP_PORT_LIMIT] = {};
	size_t i, count;
	yyjson_val *key, *pattern;
	yyjson_obj_foreach(patterns, i, count, key, pattern)
	{
		const char *name = sp_string(key);
		size_t arg = find_input(pipeline, name);
		if (arg == SIZE_MAX || seen[arg] ||
			!set_pattern(project, clause, &pipeline->inputs[arg],
				arg, pattern))
			return sp_fail(diag,
				"pipeline %s clause %zu has invalid pattern "
				"for %s",
				pipeline->name, index + 1,
				name ? name : "(input)");
		seen[arg] = true;
	}
	return SP_OK;
}

struct match_domain {
	sp_pattern_tag tags[3];
	size_t count;
};

static match_domain domain(const sp_project *project, const sp_parameter *arg)
{
	if (arg->mode == SP_OPTIONAL_ARGUMENT)
		return {{SP_MATCH_PRESENT, SP_MATCH_ABSENT}, 2};
	if (arg->mode == SP_OUTCOME_ARGUMENT)
		return {{SP_MATCH_PRESENT, SP_MATCH_ABSENT, SP_MATCH_FAILED},
			3};
	if (!strcmp(arg->type, "bool"))
		return {{SP_MATCH_TRUE, SP_MATCH_FALSE}, 2};
	char item[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	size_t length;
	if (sp_list_type(arg->type, item, sizeof(item), &length)) {
		if (length < SP_LIST_TAIL)
			return {{length ? SP_MATCH_CONS : SP_MATCH_EMPTY}, 1};
		return {{SP_MATCH_EMPTY, SP_MATCH_CONS}, 2};
	}
	if (sp_project_record(project, arg->type))
		return {{SP_MATCH_RECORD}, 1};
	return {{SP_MATCH_WILDCARD}, 1};
}

struct rows {
	uint64_t mask[(SP_PROJECT_LIMIT + 63) / 64];
};

static bool empty_rows(const rows *active)
{
	for (uint64_t part : active->mask)
		if (part)
			return false;
	return true;
}

struct coverage {
	const sp_pipeline *pipeline;
	const sp_pattern *candidate;
	match_domain domains[SP_PORT_LIMIT];
	sp_pattern_tag witness[SP_PORT_LIMIT];
	size_t work;
	bool exhausted;
};

/* Specialize the rows by one argument shape at a time. Equal row sets
 * for different constructors have the same suffix coverage.
 */
static bool useful(coverage *check, const rows *active, size_t column)
{
	if (empty_rows(active)) {
		for (size_t i = column; i < check->pipeline->input_count; ++i) {
			sp_pattern_tag tag = check->candidate
						     ? check->candidate[i].tag
						     : SP_MATCH_WILDCARD;
			check->witness[i] = tag == SP_MATCH_WILDCARD
						    ? check->domains[i].tags[0]
						    : tag;
		}
		return true;
	}
	if (column == check->pipeline->input_count)
		return false;
	sp_pattern_tag requested = check->candidate
					   ? check->candidate[column].tag
					   : SP_MATCH_WILDCARD;
	const match_domain *choices = &check->domains[column];
	rows searched[SP_COUNT(choices->tags)] = {};
	size_t used = 0;
	for (size_t i = 0; i < choices->count; ++i) {
		sp_pattern_tag choice = choices->tags[i];
		if (requested != SP_MATCH_WILDCARD && requested != choice)
			continue;
		rows next = {};
		for (size_t word = 0; word < SP_COUNT(active->mask); ++word) {
			uint64_t candidates = active->mask[word];
			while (candidates) {
				if (++check->work > 8u * 1024u * 1024u) {
					check->exhausted = true;
					return false;
				}
				unsigned bit = __builtin_ctzll(candidates);
				candidates &= candidates - 1;
				const sp_clause *clause =
					&check->pipeline
						 ->clauses[word * 64 + bit];
				sp_pattern_tag tag =
					clause->patterns[column].tag;
				if (tag == SP_MATCH_WILDCARD || tag == choice)
					next.mask[word] |= UINT64_C(1) << bit;
			}
		}
		bool duplicate = false;
		for (size_t j = 0; j < used; ++j)
			duplicate |= !memcmp(
				searched[j].mask, next.mask, sizeof(next.mask));
		if (duplicate)
			continue;
		searched[used++] = next;
		check->witness[column] = choice;
		if (useful(check, &next, column + 1))
			return true;
		if (check->exhausted)
			return false;
	}
	return false;
}

static const char *tag_name(sp_pattern_tag tag)
{
	static const char *const names[] = {"any value", "true", "false",
		"empty array", "nonempty array", "record", "present", "absent",
		"failed"};
	return names[tag];
}

static sp_status uncovered(const coverage *check, sp_diagnostic *diag)
{
	char shape[160] = {};
	size_t offset = 0;
	for (size_t i = 0; i < check->pipeline->input_count; ++i) {
		const char *name = check->pipeline->inputs[i].name;
		int written = snprintf(shape + offset, sizeof(shape) - offset,
			"%s%s=%s", i ? ", " : "", name,
			tag_name(check->witness[i]));
		if (written < 0 ||
			static_cast<size_t>(written) >= sizeof(shape) - offset)
			break;
		offset += written;
	}
	return sp_fail(diag, "pipeline %s has non-exhaustive patterns (%s)",
		check->pipeline->name, shape);
}

static sp_status check_patterns(const sp_project *project,
	const sp_pipeline *pipeline, sp_diagnostic *diag)
{
	coverage check = {};
	check.pipeline = pipeline;
	for (size_t i = 0; i < pipeline->input_count; ++i)
		check.domains[i] = domain(project, &pipeline->inputs[i]);
	rows previous = {};
	for (size_t i = 0; i < pipeline->clause_count; ++i) {
		check.candidate = pipeline->clauses[i].patterns;
		if (!useful(&check, &previous, 0)) {
			if (check.exhausted)
				return sp_fail(diag,
					"pipeline %s pattern coverage exceeds "
					"limit",
					pipeline->name);
			return sp_fail(diag,
				"pipeline %s clause %zu is shadowed",
				pipeline->name, i + 1);
		}
		previous.mask[i / 64] |= UINT64_C(1) << (i % 64);
	}
	check.candidate = nullptr;
	if (useful(&check, &previous, 0))
		return uncovered(&check, diag);
	if (check.exhausted)
		return sp_fail(diag,
			"pipeline %s pattern coverage exceeds limit",
			pipeline->name);
	return SP_OK;
}

static sp_status declare_clauses(
	sp_project *project, yyjson_val *table, sp_diagnostic *diag)
{
	size_t i, total;
	yyjson_val *key, *spec;
	yyjson_obj_foreach(table, i, total, key, spec)
	{
		sp_pipeline *pipeline = &project->pipelines[i];
		yyjson_val *clauses = yyjson_obj_get(spec, "clauses");
		size_t count = yyjson_arr_size(clauses);
		if (!yyjson_is_arr(clauses) || !count ||
			count > SP_PROJECT_LIMIT)
			return sp_fail(diag, "pipeline %s needs 1–%u clauses",
				pipeline->name, SP_PROJECT_LIMIT);
		pipeline->clauses = static_cast<sp_clause *>(
			calloc(count, sizeof(sp_clause)));
		if (!pipeline->clauses)
			return sp_fail(diag, "could not allocate clauses");
		pipeline->clause_count = count;
		size_t j, limit;
		yyjson_val *clause;
		yyjson_arr_foreach(clauses, j, limit, clause)
		{
			if (declare_clause(project, pipeline, j, clause,
				    diag) != SP_OK)
				return SP_ERROR;
		}
		if (check_patterns(project, pipeline, diag) != SP_OK)
			return SP_ERROR;
	}
	return SP_OK;
}

sp_call_mode sp_optional_call_mode(const char *action)
{
	if (action && !strcmp(action, "optional.map"))
		return SP_CALL_MAP;
	if (action && !strcmp(action, "optional.flat-map"))
		return SP_CALL_FLAT_MAP;
	return SP_CALL_DIRECT;
}

struct call_edges {
	bool *reach;
	bool *ordinary;
	size_t count;
};

static sp_status list_calls(
	const sp_project *project, const call_edges *edges, sp_diagnostic *diag)
{
	for (size_t i = 0; i < edges->count; ++i) {
		const sp_pipeline *pipeline = &project->pipelines[i];
		size_t row = i * edges->count;
		for (size_t j = 0; j < pipeline->clause_count; ++j) {
			const sp_clause *clause = &pipeline->clauses[j];
			if (clause->tail)
				edges->reach[row +
					     (clause->tail -
						     project->pipelines)] =
					true;
			size_t k, count;
			yyjson_val *node;
			yyjson_arr_foreach(clause->nodes, k, count, node)
			{
				yyjson_val *call = yyjson_obj_get(node, "call");
				if (!call) {
					const char *action = text(node, "action");
					if (sp_optional_call_mode(action) ==
					    SP_CALL_DIRECT)
						continue;
					call = yyjson_obj_get(yyjson_obj_get(
						node, "settings"), "pipeline");
				}
				const char *name = sp_string(call);
				const sp_pipeline *target =
					sp_project_pipeline(project, name);
				if (!target)
					return sp_fail(diag,
						"pipeline %s clause %zu calls "
						"unknown pipeline %s",
						pipeline->name, j + 1,
						name ? name : "(invalid)");
				size_t edge =
					row + (target - project->pipelines);
				edges->reach[edge] = true;
				edges->ordinary[edge] = true;
			}
		}
	}
	return SP_OK;
}

static bool recursive_pair(const call_edges *edges, size_t left, size_t right)
{
	return edges->reach[left * edges->count + right] &&
	       edges->reach[right * edges->count + left];
}

static sp_status check_group(const sp_project *project, const call_edges *edges,
	size_t i, sp_diagnostic *diag)
{
	const sp_pipeline *pipeline = &project->pipelines[i];
	if (pipeline->decreases == SIZE_MAX)
		return sp_fail(diag,
			"recursive pipeline %s needs a decreasing input",
			pipeline->name);
	for (size_t j = 0; j < edges->count; ++j) {
		if (!recursive_pair(edges, i, j))
			continue;
		const sp_pipeline *other = &project->pipelines[j];
		if (edges->ordinary[i * edges->count + j])
			return sp_fail(diag,
				"recursive call %s to %s must be a tail call",
				pipeline->name, other->name);
		if (other->decreases == SIZE_MAX)
			continue;
		const char *type = pipeline->inputs[pipeline->decreases].type;
		const char *other_type = other->inputs[other->decreases].type;
		if (strcmp(type, other_type) ||
			strcmp(pipeline->result_type, other->result_type) ||
			pipeline->result_optional != other->result_optional)
			return sp_fail(diag,
				"recursive pipelines %s and %s must share "
				"result and decreasing types",
				pipeline->name, other->name);
	}
	return SP_OK;
}

static sp_status check_tail(const call_edges *edges, const sp_project *project,
	size_t i, size_t clause_index, sp_diagnostic *diag)
{
	const sp_pipeline *pipeline = &project->pipelines[i];
	const sp_clause *clause = &pipeline->clauses[clause_index];
	const sp_pipeline *target = clause->tail;
	if (!target)
		return SP_OK;
	size_t j = target - project->pipelines;
	if (!recursive_pair(edges, i, j))
		return sp_fail(diag,
			"pipeline %s clause %zu tail call must stay in its "
			"recursive group",
			pipeline->name, clause_index + 1);
	const sp_pattern *pattern = &clause->patterns[pipeline->decreases];
	const char *name = target->inputs[target->decreases].name;
	yyjson_val *argument = yyjson_obj_get(clause->tail_inputs, name);
	const char *var = text(argument, "var");
	if (pattern->tag != SP_MATCH_CONS || !pattern->tail || !var ||
		yyjson_obj_size(argument) != 1 || strcmp(var, pattern->tail))
		return sp_fail(diag,
			"pipeline %s clause %zu must pass the matched tail to "
			"%s.%s",
			pipeline->name, clause_index + 1, target->name, name);
	return SP_OK;
}

static size_t measure_call_depth(
	const call_edges *edges, sp_pipeline *pipelines, size_t index)
{
	if (pipelines[index].call_depth)
		return pipelines[index].call_depth;

	/* Tail calls share a level. Any member of the group can make an
	 * ordinary call to a group farther down the acyclic call graph.
	 */
	size_t depth = 1;
	for (size_t i = 0; i < edges->count; ++i) {
		if (i != index && !recursive_pair(edges, index, i))
			continue;
		const bool *calls = edges->ordinary + i * edges->count;
		for (size_t j = 0; j < edges->count; ++j) {
			if (!calls[j])
				continue;
			size_t nested = measure_call_depth(edges, pipelines, j);
			if (nested >= depth)
				depth = nested + 1;
		}
	}
	for (size_t i = 0; i < edges->count; ++i)
		if (i == index || recursive_pair(edges, index, i))
			pipelines[i].call_depth = depth;
	return depth;
}

static sp_status check_calls(sp_project *project, sp_diagnostic *diag)
{
	size_t count = project->pipeline_count;
	if (!count)
		return SP_OK;
	auto *data =
		static_cast<bool *>(calloc(2 * count * count, sizeof(bool)));
	if (!data)
		return sp_fail(diag, "could not allocate call graph");
	call_edges edges = {data, data + count * count, count};
	sp_status status = list_calls(project, &edges, diag);
	if (status == SP_OK) {
		close_edges(edges.reach, count);
		for (size_t i = 0; i < count && status == SP_OK; ++i)
			if (recursive_pair(&edges, i, i))
				status = check_group(project, &edges, i, diag);
	}
	for (size_t i = 0; i < count && status == SP_OK; ++i) {
		const sp_pipeline *pipeline = &project->pipelines[i];
		for (size_t j = 0;
			j < pipeline->clause_count && status == SP_OK; ++j)
			status = check_tail(&edges, project, i, j, diag);
	}
	if (status == SP_OK)
		for (size_t i = 0; i < count; ++i)
			measure_call_depth(&edges, project->pipelines, i);
	free(data);
	return status;
}

void sp_project_destroy(sp_project *project)
{
	if (!project)
		return;
	for (size_t i = 0; i < project->record_count; ++i)
		free(project->records[i].fields);
	free(project->records);
	for (size_t i = 0; i < project->pipeline_count; ++i) {
		sp_pipeline *pipeline = &project->pipelines[i];
		for (size_t j = 0; j < pipeline->clause_count; ++j) {
			free(pipeline->clauses[j].patterns);
			free(pipeline->clauses[j].variables);
		}
		free(pipeline->clauses);
		free(pipeline->inputs);
	}
	free(project->pipelines);
	free(project);
}

sp_status sp_project_build(const sp_registry *registry, yyjson_val *root,
	sp_project **out, sp_diagnostic *diag)
{
	static const char *const keys[] = {"format", "entry", "records",
		"pipelines", "event_queue_capacity", "buffer_pool_bytes"};
	static const char *const entry_keys[] = {"name", "nodes"};
	*out = nullptr;
	yyjson_val *format = yyjson_obj_get(root, "format");
	bool fixed_lists = yyjson_equals_str(format, "stream-pipeline/3");
	if (!properties(root, keys, SP_COUNT(keys)) ||
		(!fixed_lists &&
			!yyjson_equals_str(format, "stream-pipeline/2")))
		return sp_fail(diag,
			"expected a stream-pipeline/2 or /3 document");
	if (!fixed_lists && yyjson_obj_get(root, "buffer_pool_bytes"))
		return sp_fail(diag, "buffer_pool_bytes requires a v3 project");
	yyjson_val *entry = yyjson_obj_get(root, "entry");
	const char *name = text(entry, "name");
	yyjson_val *nodes = yyjson_obj_get(entry, "nodes");
	size_t count = yyjson_arr_size(nodes);
	if (!properties(entry, entry_keys, SP_COUNT(entry_keys)) ||
		!name_ok(name) || !count || count > SP_PROJECT_LIMIT)
		return sp_fail(diag, "expected a named entry with 1–%u cards",
			SP_PROJECT_LIMIT);
	auto *project =
		static_cast<sp_project *>(calloc(1, sizeof(sp_project)));
	if (!project)
		return sp_fail(diag, "could not allocate project");
	project->registry = registry;
	project->fixed_lists = fixed_lists;
	project->entry_name = name;
	project->entry_nodes = nodes;
	yyjson_val *pipelines = yyjson_obj_get(root, "pipelines");
	sp_status status =
		declare_records(project, yyjson_obj_get(root, "records"), diag);
	if (status == SP_OK)
		status = declare_pipelines(project, pipelines, diag);
	if (status == SP_OK)
		status = declare_clauses(project, pipelines, diag);
	if (status == SP_OK)
		status = check_calls(project, diag);
	if (status == SP_OK)
		*out = project;
	else
		sp_project_destroy(project);
	return status;
}
