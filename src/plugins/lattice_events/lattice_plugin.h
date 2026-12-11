#ifndef STREAM_PIPELINE_LATTICE_PLUGIN_H
#define STREAM_PIPELINE_LATTICE_PLUGIN_H

#include <stream_pipeline/plugin.h>

/* Private compiler interface shared by the runtime and Lattice module.
 * The registry borrows the table for the lifetime of the loaded module.
 */
#define SP_LATTICE_COMPILER_ENTRY "sp_lattice_compiler_v1"

#ifdef __cplusplus
extern "C" {
#endif
bool lattice_accessor_action(const sp_action *action);
sp_status lattice_accessor_subscription(const sp_action *action,
	sp_settings settings, char *component, size_t capacity,
	bool *all_components, sp_diagnostic *diag);
#ifdef __cplusplus
}
#endif

struct sp_lattice_compiler {
	bool (*source_action)(const sp_action *action);
	bool (*subcard_action)(const sp_action *action);
	/* Resolve an accessor sub-card's subscription. component is NULL when
	 * the selected field needs no Entity component. all_components selects
	 * every Entity component instead.
	 */
	sp_status (*subcard_subscription)(const sp_action *action,
		sp_settings settings, char *component, size_t capacity,
		bool *all_components, sp_diagnostic *diag);
};

#endif
