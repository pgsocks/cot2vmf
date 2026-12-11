#ifndef STREAM_PIPELINE_XML_PLUGIN_H
#define STREAM_PIPELINE_XML_PLUGIN_H

#include <stream_pipeline/plugin.h>

struct _xmlDoc;

/* The core cast only needs the original text, while the XML module owns the
 * parsed document and its destructor.
 */
struct sp_xml {
	const char *text;
	size_t size;
	_xmlDoc *document;
};

__attribute__((visibility("default")))
sp_status sp_emit_xml(sp_emit emit, void *context, const char *text,
	size_t size, sp_diagnostic *diag);

/* Borrow the original UTF-8 text for the lifetime of the XML value. */
inline sp_span sp_xml_text(const sp_value *value)
{
	const auto *xml = static_cast<const sp_xml *>(
		sp_get_object(value, "xml"));
	return xml ? sp_span{reinterpret_cast<const uint8_t *>(xml->text),
			     xml->size}
		   : sp_span{};
}

#endif
