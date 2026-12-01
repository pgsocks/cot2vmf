#include "internal.h"

#include <cot/cot.h>
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>
#include <tak_gateway/gateway.h>

#include <stdlib.h>
#include <string.h>

#if LIBXML_VERSION >= 21400
static xmlParserErrors deny_resource(void *, const char *, const char *,
	xmlResourceType, xmlParserInputFlags, xmlParserInputPtr *out)
{
	*out = nullptr;
	return XML_IO_LOAD_ERROR;
}
#else
static xmlParserInputPtr deny_entity(
	const char *, const char *, xmlParserCtxtPtr)
{
	return nullptr;
}
#endif

static xmlDocPtr parse_xml(const char *text, size_t size)
{
	xmlParserCtxtPtr context = xmlNewParserCtxt();
	if (!context)
		return nullptr;
	int flags = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING;
#if LIBXML_VERSION >= 21400
	xmlCtxtSetResourceLoader(context, deny_resource, nullptr);
	flags |= XML_PARSE_NO_XXE;
#endif
	xmlDocPtr doc =
		xmlCtxtReadMemory(context, text, size, nullptr, "UTF-8", flags);
	xmlFreeParserCtxt(context);
	if (doc && (doc->intSubset || doc->extSubset)) {
		xmlFreeDoc(doc);
		return nullptr;
	}
	return doc;
}

static void destroy_xml(void *object)
{
	auto *xml = static_cast<sp_xml *>(object);
	xmlFreeDoc(static_cast<xmlDocPtr>(xml->document));
	free(xml);
}

static sp_value *parse_xml_literal(
	sp_settings json, const sp_literal_reader *, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(json);
	yyjson_val *root = yyjson_doc_get_root(doc);
	sp_value *value =
		sp_make_xml(yyjson_get_str(root), yyjson_get_len(root));
	yyjson_doc_free(doc);
	if (!value)
		sp_fail(diag, "invalid XML or forbidden document type");
	return value;
}

static const sp_type_descriptor xml_type = {
	"xml", SP_LITERAL_TEXT, parse_xml_literal};

sp_value *sp_make_xml(const char *text, size_t size)
{
	if (!text || !size || size > SP_VALUE_LIMIT || memchr(text, 0, size))
		return nullptr;
	auto *xml = static_cast<sp_xml *>(malloc(sizeof(sp_xml) + size + 1));
	if (!xml)
		return nullptr;
	auto *copy = reinterpret_cast<char *>(xml + 1);
	memcpy(copy, text, size);
	copy[size] = '\0';
	xmlDocPtr doc = parse_xml(copy, size);
	if (!doc) {
		free(xml);
		return nullptr;
	}
	*xml = {copy, size, doc};
	sp_value *value = sp_make_typed_object(&xml_type, xml, destroy_xml);
	if (!value)
		destroy_xml(xml);
	return value;
}

const sp_xml *sp_get_xml(const sp_value *value)
{
	return static_cast<const sp_xml *>(sp_get_object(value, "xml"));
}

static sp_status emit_xml(sp_emit emit, void *context, const char *text,
	size_t size, sp_diagnostic *diag)
{
	sp_value *value = sp_make_xml(text, size);
	return value ? sp_emit_owned(emit, context, 0, value)
		     : sp_fail(diag, "invalid XML or forbidden document type");
}

static sp_status xml_parse(void *, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	sp_span text = sp_get_span(in[0]);
	return emit_xml(emit, context,
		reinterpret_cast<const char *>(text.data), text.size, diag);
}

struct selection {
	xmlXPathCompExprPtr path;
	yyjson_doc *settings;
};

static bool namespaces(xmlXPathContextPtr context, yyjson_doc *settings)
{
	yyjson_val *map =
		yyjson_obj_get(yyjson_doc_get_root(settings), "namespaces");
	if (!map)
		return true;
	if (!yyjson_is_obj(map))
		return false;
	size_t index, count;
	yyjson_val *key, *value;
	yyjson_obj_foreach(map, index, count, key, value)
	{
		const char *prefix = sp_string(key);
		const char *href = sp_string(value);
		if (!prefix || !*prefix || !href || !*href ||
			xmlValidateNCName(BAD_CAST prefix, 0) ||
			xmlXPathRegisterNs(
				context, BAD_CAST prefix, BAD_CAST href))
			return false;
	}
	return true;
}

static void quiet_xml(void *, const xmlError *) {}

static sp_status xpath_prepare(void **state, sp_settings settings,
	const sp_value *const *, size_t, sp_diagnostic *diag)
{
	auto *select = static_cast<selection *>(calloc(1, sizeof(selection)));
	if (!select)
		return sp_fail(diag, "could not allocate XPath");
	*state = select;
	select->settings = sp_parse(settings);
	const char *path = sp_string(yyjson_obj_get(
		yyjson_doc_get_root(select->settings), "expression"));
	xmlXPathContextPtr context = xmlXPathNewContext(nullptr);
	if (context && path && namespaces(context, select->settings)) {
		context->error = quiet_xml;
		context->flags |= XML_XPATH_CHECKNS;
		select->path = xmlXPathCtxtCompile(context, BAD_CAST path);
	}
	xmlXPathFreeContext(context);
	return select->path ? SP_OK
			    : sp_fail(diag, "invalid XPath or namespaces");
}

static void xpath_destroy(void *state)
{
	auto *select = static_cast<selection *>(state);
	xmlXPathFreeCompExpr(select->path);
	yyjson_doc_free(select->settings);
	free(select);
}

static sp_status xpath(void *state, uint64_t, const sp_value *const *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *select = static_cast<const selection *>(state);
	const sp_xml *value = sp_get_xml(in[0]);
	xmlDocPtr xml =
		value ? static_cast<xmlDocPtr>(value->document) : nullptr;
	xmlXPathContextPtr xp = xml ? xmlXPathNewContext(xml) : nullptr;
	xmlXPathObjectPtr result = nullptr;
	if (xp && namespaces(xp, select->settings)) {
		xp->error = quiet_xml;
		xp->node = xmlDocGetRootElement(xml);
		xp->opLimit = 1000000;
		result = xmlXPathCompiledEval(select->path, xp);
	}
	sp_status status = SP_OK;
	if (!result) {
		status = sp_fail(diag, "XPath evaluation failed");
	} else if (result->type != XPATH_NODESET ||
		   !xmlXPathNodeSetIsEmpty(result->nodesetval)) {
		xmlChar *text = xmlXPathCastToString(result);
		status = text ? sp_emit_owned(emit, context, 0,
					sp_make_text(
						reinterpret_cast<char *>(text),
						xmlStrlen(text)))
			      : sp_fail(diag, "could not convert XPath result "
					      "to text");
		xmlFree(text);
	}
	xmlXPathFreeObject(result);
	xmlXPathFreeContext(xp);
	return status;
}

static sp_status cot_xml(const sp_value *input, sp_emit emit, void *context,
	sp_diagnostic *diag, bool normalize)
{
	const sp_xml *xml = sp_get_xml(input);
	if (!xml)
		return sp_fail(
			diag, "invalid CoT XML or forbidden document type");

	cot_decoded_event *event = nullptr;
	cot_diagnostic detail = {};
	cot_status code = cot_decode_ex(COT_FORMAT_XML,
		reinterpret_cast<const uint8_t *>(xml->text), xml->size, &event,
		&detail);
	sp_status status;
	if (code != COT_STATUS_OK) {
		status = sp_fail(diag, "CoT: %s%s%s", cot_status_string(code),
			detail.path ? " at " : "",
			detail.path ? detail.path : "");
	} else if (normalize) {
		cot_buffer output = {};
		code = cot_encode(
			COT_FORMAT_XML, cot_decoded_event_get(event), &output);
		status = code == COT_STATUS_OK
				 ? emit_xml(emit, context,
					   reinterpret_cast<const char *>(
						   output.data),
					   output.size, diag)
				 : sp_fail(diag, "CoT: %s",
					   cot_status_string(code));
		cot_buffer_destroy(&output);
	} else {
		status = emit(context, 0, input);
	}
	cot_decoded_event_destroy(event);
	return status;
}

static sp_status cot_validate(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	return cot_xml(in[0], emit, context, diag, false);
}

static sp_status cot_normalize(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	return cot_xml(in[0], emit, context, diag, true);
}

static sp_status tak_datagram(void *, uint64_t, const sp_value *const *in,
	size_t, sp_emit emit, void *context, sp_diagnostic *diag)
{
	sp_span bytes = sp_get_span(in[0]);
	if (!bytes.data)
		return sp_fail(diag, "invalid datagram octets");
	tg_message message = {};
	tg_status code = tg_datagram_decode(TG_DATAGRAM_AUTO,
		{bytes.data, bytes.size}, 0, nullptr, &message);
	tg_buffer xml = {};
	tg_normalize_report report = {};
	if (code == TG_OK)
		code = tg_normalize(message.encoding,
			{message.bytes.data, message.bytes.size},
			TG_PRESERVE_OPAQUE, nullptr, &xml, &report);
	sp_status status = SP_OK;
	if (code == TG_OK)
		status = emit_xml(emit, context,
			reinterpret_cast<const char *>(xml.data), xml.size,
			diag);
	else if (code != TG_NO_EVENT)
		status = sp_fail(
			diag, "TAK datagram normalization failed (%d)", code);
	tg_buffer_release(&xml);
	tg_buffer_release(&message.bytes);
	return status;
}

static const sp_port xml[] = {{"xml", "xml", 0}};
static const sp_port text[] = {{"text", "text", 0}};
static const sp_port bytes[] = {{"data", "octets", 0}};
static const sp_setting expression[] = {
	{"expression", "text", 1}, {"namespaces", "json", 0}};
static const sp_action actions[] = {
	{"xml.parse", "Parse XML", text, 1, xml, 1, nullptr, 0, 0, nullptr,
		nullptr, xml_parse, nullptr},
	{"xml.xpath", "Select XPath", xml, 1, text, 1, expression, 2, 0,
		xpath_prepare, nullptr, xpath, xpath_destroy},
	{"cot.validate", "Validate CoT", xml, 1, xml, 1, nullptr, 0, 0, nullptr,
		nullptr, cot_validate, nullptr},
	{"cot.normalize", "Normalize CoT", xml, 1, xml, 1, nullptr, 0, 0,
		nullptr, nullptr, cot_normalize, nullptr},
	{"tak.datagram", "Normalize TAK datagram", bytes, 1, xml, 1, nullptr, 0,
		0, nullptr, nullptr, tak_datagram, nullptr}};

sp_status sp_xml_register(const sp_host_v3 *host)
{
	if (!host || host->abi_version != SP_ABI_V3 || !host->add_type)
		return SP_ERROR;
#if LIBXML_VERSION < 21400
	/* The runner owns this process and uses the loader for every parse. */
	xmlInitParser();
	xmlSetExternalEntityLoader(deny_entity);
#endif
	if (host->add_type(host->context, &xml_type) != SP_OK)
		return SP_ERROR;
	return sp_register(host, actions, SP_COUNT(actions));
}
