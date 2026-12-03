#ifndef STREAM_PIPELINE_XML_PLUGIN_H
#define STREAM_PIPELINE_XML_PLUGIN_H

#include <stream_pipeline/plugin.h>

sp_value *sp_make_xml(const char *text, size_t size);
sp_status sp_emit_xml(sp_emit emit, void *context, const char *text,
	size_t size, sp_diagnostic *diag);
/* Borrow the original UTF-8 text for the lifetime of the XML value. */
sp_span sp_xml_text(const sp_value *value);
sp_status sp_xml_register(const sp_host_v3 *host);

#endif
