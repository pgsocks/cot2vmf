#include "internal.h"

static sp_status pack(void *, uint64_t, const sp_value *const *inputs,
	size_t count, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const char *type = sp_invocation_output_type(context, 0);
	sp_value *value = sp_make_tuple_class(type, inputs, count, 0);
	if (!value)
		return sp_fail(diag, "could not construct tuple");
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status unpack(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	for (size_t i = 0; i < sp_get_count(inputs[0]); ++i)
		if (emit(context, i, sp_get_item(inputs[0], i)) != SP_OK)
			return SP_ERROR;
	return SP_OK;
}

static sp_status default_value(void *, uint64_t,
	const sp_value *const *inputs, size_t, sp_emit emit, void *context,
	sp_diagnostic *)
{
	const sp_value *value = sp_get_item(inputs[0], 0);
	return emit(context, 0, value ? value : inputs[1]);
}

static sp_status make_optional(void *, uint64_t, const sp_value *const *inputs,
	size_t count, sp_emit emit, void *context, sp_diagnostic *diag)
{
	const char *type = sp_invocation_output_type(context, 0);
	const sp_value *member = count ? inputs[0] : nullptr;
	sp_value *value = sp_make_optional_class(type, member, 0);
	if (!value)
		return sp_fail(diag, "could not construct optional");
	return sp_emit_owned(emit, context, 0, value);
}

static sp_status is_present(void *, uint64_t, const sp_value *const *inputs,
	size_t, sp_emit emit, void *context, sp_diagnostic *)
{
	return sp_emit_owned(emit, context, 0,
		sp_make_bool_class(sp_get_count(inputs[0]) != 0, 0));
}

static sp_status each(void *, uint64_t, bool, const sp_value *const *inputs,
	size_t, sp_event_writer *writer, sp_diagnostic *)
{
	const sp_value *value = sp_get_item(inputs[0], 0);
	if (!value)
		return SP_END;
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	return sp_event_push(writer, permit, &value, 1) == SP_OK ?
		SP_END : SP_ERROR;
}

static sp_status plan_pack(sp_settings, const char *const *,
	const sp_value_bound *, size_t count, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *, sp_diagnostic *)
{
	outputs[0] = {true, count * sizeof(sp_value *)};
	if (!sp_plan_fresh_output(0, 0))
		return SP_ERROR;
	for (size_t i = 0; i < count; ++i) {
		char path[] = {static_cast<char>('0' + i), 0};
		if (!sp_plan_forward_member(0, path, i, ""))
			return SP_ERROR;
	}
	return SP_OK;
}

static sp_status plan_unpack(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *, sp_value_bound *,
	size_t count, sp_action_memory *, sp_diagnostic *)
{
	for (size_t i = 0; i < count; ++i) {
		char path[] = {static_cast<char>('0' + i), 0};
		if (!sp_plan_forward_member(i, "", 0, path))
			return SP_ERROR;
	}
	return SP_OK;
}

static sp_status plan_optional(sp_settings, const char *const *,
	const sp_value_bound *, size_t count, const char *const *,
	sp_value_bound *, size_t, sp_action_memory *, sp_diagnostic *)
{
	return sp_plan_forward_member(0, "", 0, "0") &&
		(count == 1 || sp_plan_forward_member(0, "", 1, "")) ?
		SP_OK : SP_ERROR;
}

static sp_status plan_presence(sp_settings, const char *const *,
	const sp_value_bound *, size_t, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *, sp_diagnostic *)
{
	outputs[0] = {true, 0};
	return sp_plan_borrowed_input(0) && sp_plan_fresh_output(0, 0) ?
		SP_OK : SP_ERROR;
}

sp_status sp_register_new_core(const sp_host_v5 *host)
{
	static const sp_port members[] = {
		{"first", "$A", 0}, {"second", "$B", 0}, {"third", "$C", 0}};
	static const sp_port pair[] = {{"tuple", "tuple<$A,$B>", 0}};
	static const sp_port triple[] = {{"tuple", "tuple<$A,$B,$C>", 0}};
	static const sp_port optional[] = {
		{"value", "optional<$A>", 0}, {"fallback", "$A", 0}};
	static const sp_port value[] = {{"value", "$A", 0}};
	static const sp_port selected[] = {{"value", "optional<$type>", 0}};
	static const sp_port flag[] = {{"value", "bool", 0}};
	static const sp_setting type[] = {{"type", "text", 1}};
	static const sp_allocation_class pair_class = {
		sp_composite_allocation_size("tuple<bool,bool>"), 0, 1};
	static const sp_allocation_class triple_class = {
		sp_composite_allocation_size("tuple<bool,bool,bool>"), 0, 1};
	static const sp_allocation_class some_class = {
		sp_composite_allocation_size("optional<bool>"), 0, 1};
	static const sp_allocation_class scalar_class = {
		sp_value_allocation_size(0), 0, 1};
	static const struct {
		sp_action action;
		sp_plan_memory plan;
		const sp_allocation_class *allocation;
	} cards[] = {
		{{"tuple.pack2", "Pack Tuple (2)", members, 2, pair, 1,
		  nullptr, 0, 0, nullptr, nullptr, pack, nullptr},
		 plan_pack, &pair_class},
		{{"tuple.pack3", "Pack Tuple (3)", members, 3, triple, 1,
		  nullptr, 0, 0, nullptr, nullptr, pack, nullptr},
		 plan_pack, &triple_class},
		{{"tuple.unpack2", "Unpack Tuple (2)", pair, 1, members, 2,
		  nullptr, 0, 0, nullptr, nullptr, unpack, nullptr},
		 plan_unpack, nullptr},
		{{"tuple.unpack3", "Unpack Tuple (3)", triple, 1, members, 3,
		  nullptr, 0, 0, nullptr, nullptr, unpack, nullptr},
		 plan_unpack, nullptr},
		{{"optional.default", "Optional Default", optional, 2, value, 1,
		  nullptr, 0, 0, nullptr, nullptr, default_value, nullptr},
		 plan_optional, nullptr},
		{{"optional.none", "None", nullptr, 0, selected, 1, type, 1,
		  SP_STARTUP, nullptr, nullptr, make_optional, nullptr},
		 plan_pack, &scalar_class},
		{{"optional.some", "Some", value, 1, optional, 1,
		  nullptr, 0, 0, nullptr, nullptr, make_optional, nullptr},
		 plan_pack, &some_class},
		{{"optional.is-present", "Is Present", optional, 1, flag, 1,
		  nullptr, 0, 0, nullptr, nullptr, is_present, nullptr},
		 plan_presence, &scalar_class}
	};
	static const sp_producer producer = {
		{"optional.each", "Each Present Value", optional, 1, value, 1},
		each, nullptr};
	for (const auto &card : cards) {
		const sp_action *action = &card.action;
		if (host->add_action(host->context, action) ||
		    host->add_memory_plan(host->context, action, card.plan) ||
		    host->require_class_allocations(host->context, action))
			return SP_ERROR;
		if (card.allocation &&
		    (host->add_allocation_classes(host->context, action,
			card.allocation, 1) ||
		     host->require_class_outputs(host->context, action)))
			return SP_ERROR;
	}
	if (host->add_producer(host->context, &producer) ||
	    host->add_memory_plan(host->context, &producer.action,
		plan_optional) ||
	    host->require_class_allocations(host->context, &producer.action))
		return SP_ERROR;
	return SP_OK;
}
