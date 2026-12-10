#ifndef STREAM_PIPELINE_PROJECT_H
#define STREAM_PIPELINE_PROJECT_H

#include "internal.h"

#define SP_PROJECT_LIMIT 256u
#define SP_VARIABLE_LIMIT (SP_PORT_LIMIT * 4u)

enum sp_argument_mode {
	SP_REQUIRED_ARGUMENT,
	SP_OPTIONAL_ARGUMENT,
	SP_OUTCOME_ARGUMENT
};

enum sp_call_mode {
	SP_CALL_DIRECT,
	SP_CALL_MAP,
	SP_CALL_FLAT_MAP
};

sp_call_mode sp_optional_call_mode(const char *action);

struct sp_parameter {
	const char *name;
	const char *type;
	sp_argument_mode mode;
};

struct sp_record_field {
	const char *name;
	const char *type;
	bool optional;
};

struct sp_record {
	const char *name;
	char type[SP_TYPE_MAX_BYTES + 1];
	sp_record_field *fields;
	size_t field_count;
};

enum sp_pattern_tag {
	SP_MATCH_WILDCARD,
	SP_MATCH_TRUE,
	SP_MATCH_FALSE,
	SP_MATCH_EMPTY,
	SP_MATCH_CONS,
	SP_MATCH_RECORD,
	SP_MATCH_PRESENT,
	SP_MATCH_ABSENT,
	SP_MATCH_FAILED
};

struct sp_pattern {
	sp_pattern_tag tag;
	const char *tail;
};

enum sp_variable_origin {
	SP_VARIABLE_ARGUMENT,
	SP_VARIABLE_HEAD,
	SP_VARIABLE_TAIL,
	SP_VARIABLE_FIELD,
	SP_VARIABLE_PRESENT,
	SP_VARIABLE_DIAGNOSTIC
};

struct sp_variable {
	const char *name;
	char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	sp_variable_origin origin;
	size_t argument;
	size_t field;
};

struct sp_pipeline;

struct sp_clause {
	sp_pattern *patterns;
	sp_variable *variables;
	size_t variable_count;
	yyjson_val *nodes;
	yyjson_val *returned;
	const char *tail_name;
	const sp_pipeline *tail;
	yyjson_val *tail_inputs;
	sp_graph *graph;
};

struct sp_pipeline {
	const char *name;
	sp_parameter *inputs;
	size_t input_count;
	const char *result_type;
	bool result_optional;
	size_t decreases; /* SIZE_MAX for an unspecified decreasing argument. */
	size_t call_depth;
	sp_clause *clauses;
	size_t clause_count;
};

struct sp_project {
	const sp_registry *registry;
	bool fixed_lists;
	const char *entry_name;
	yyjson_val *entry_nodes;
	sp_record *records;
	size_t record_count;
	sp_pipeline *pipelines;
	size_t pipeline_count;
};

/* Project metadata borrows the registry and parsed JSON document. Clause
 * graphs are compiled and destroyed by the caller. On failure *out is NULL.
 */
sp_status sp_project_build(const sp_registry *registry, yyjson_val *root,
	sp_project **out, sp_diagnostic *diag);
void sp_project_destroy(sp_project *project);

const sp_pipeline *sp_project_pipeline(
	const sp_project *project, const char *name);
const sp_record *sp_project_record(const sp_project *project, const char *type);
const sp_record_field *sp_record_find_field(
	const sp_record *record, const char *name);
bool sp_project_type(const sp_project *project, const char *type);
bool sp_project_port_type(const sp_project *project, const char *type);

#endif
