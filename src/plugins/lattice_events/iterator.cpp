#include "iterator.h"
#include "message.h"
#include "plugin_support.h"

#include <stdio.h>

enum { CURSOR, VIEW, TUPLE };

/* The scheduler retains the message and optional context throughout the
 * activation, including between polls blocked on the event queue.
 */
struct item_cursor {
	lattice_path path;
	int index;
	int count;
};

static sp_status prepare_items(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *cursor = static_cast<item_cursor *>(
		sp_allocate_class(CURSOR, sizeof(item_cursor)));
	if (!cursor)
		return sp_fail(diag, "could not allocate Lattice iterator");
	*cursor = {};
	*state = cursor;
	return lattice_resolve_path(settings, true, nullptr, &cursor->path,
		diag);
}

static sp_value *pair_item(const sp_value *item, const sp_value *context)
{
	char type[SP_TYPE_EXPRESSION_MAX_BYTES + 1];
	int size = snprintf(type, sizeof(type), "tuple<lattice.message,%s>",
		sp_value_type(context));
	const sp_value *members[] = {item, context};
	return size > 0 && static_cast<size_t>(size) < sizeof(type) ?
		sp_make_tuple_class(type, members, SP_COUNT(members), TUPLE) :
		nullptr;
}

static sp_status poll_items(void *state, uint64_t, bool first,
	const sp_value *const *inputs, size_t input_count,
	sp_event_writer *writer, sp_diagnostic *diag)
{
	auto *cursor = static_cast<item_cursor *>(state);
	if (first) {
		cursor->index = 0;
		if (lattice_collection_size(inputs[0], &cursor->path,
		    &cursor->count, diag) != SP_OK)
			return SP_ERROR;
	}
	if (cursor->index == cursor->count)
		return SP_END;
	sp_event_permit permit;
	if (!sp_event_try_reserve(writer, &permit))
		return SP_IDLE;
	const sp_value *value = lattice_item_view(inputs[0], &cursor->path,
		cursor->index, VIEW, diag);
	if (!value)
		return SP_ERROR;
	if (input_count == 2) {
		sp_value *tuple = pair_item(value, inputs[1]);
		sp_value_release(value);
		if (!tuple)
			return sp_fail(diag, "could not pair Lattice item "
				"with its context");
		value = tuple;
	}
	sp_status status = sp_event_push(writer, permit, &value, 1);
	sp_value_release(value);
	if (status != SP_OK)
		return sp_fail(diag, "could not publish Lattice item");
	++cursor->index;
	return cursor->index == cursor->count ? SP_END : SP_OK;
}

static sp_status plan_items(sp_settings settings, const char *const *,
	const sp_value_bound *, size_t count, const char *const *,
	sp_value_bound *outputs, size_t, sp_action_memory *,
	sp_diagnostic *diag)
{
	lattice_path path = {};
	if (lattice_resolve_path(settings, true, nullptr, &path, diag) != SP_OK)
		return SP_ERROR;
	bool tuple = count == 2;
	outputs[0] = {true, tuple ? 2 * sizeof(sp_value *) :
		lattice_message_size()};
	if (tuple && !sp_plan_forward_member(0, "1", 1, ""))
		return SP_ERROR;
	return sp_plan_fresh_output(tuple ? TUPLE : VIEW, 0) ? SP_OK : SP_ERROR;
}

sp_status lattice_iterator_register(const sp_host_v5 *host)
{
	static const sp_port inputs[] = {
		{"message", "lattice.message", SP_OPTIONAL},
		{"context", "$A", 0}};
	static const sp_port item[] = {{"item", "lattice.message", 0}};
	static const sp_port tuple[] = {
		{"tuple", "tuple<lattice.message,$A>", 0}};
	static const sp_setting settings[] = {
		{"scope", "text", 0}, {"path", "text", 1}};
	static const sp_producer producers[] = {
		{{"lattice.each-item", "Lattice Each Item", inputs, 1, item, 1,
			settings, SP_COUNT(settings), 0, prepare_items,
			nullptr, nullptr, sp_deallocate}, poll_items, nullptr},
		{{"lattice.each-item-with-context",
			"Lattice Each Item with Context", inputs, 2, tuple, 1,
			settings, SP_COUNT(settings), 0, prepare_items,
			nullptr, nullptr, sp_deallocate}, poll_items, nullptr}
	};
	static const sp_allocation_class classes[] = {
		{sizeof(item_cursor), 1, 0},
		{sp_backed_object_allocation_size(lattice_message_size()),
			0, 1},
		{sp_composite_allocation_size("tuple<lattice.message,bool>"),
			0, 1}
	};
	for (const auto &producer : producers) {
		const sp_action *action = &producer.action;
		size_t slots = action->input_count == 2 ? TUPLE + 1 : VIEW + 1;
		if (host->add_producer(host->context, &producer) != SP_OK ||
		    host->add_memory_plan(host->context, action, plan_items) ||
		    host->add_allocation_classes(host->context, action,
			classes, slots) ||
		    host->require_class_allocations(host->context, action) ||
		    host->require_class_outputs(host->context, action))
			return SP_ERROR;
	}
	return SP_OK;
}
