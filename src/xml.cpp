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
	if (!text || !size || size > SP_VALUE_LIMIT || memchr(text, 0, size))
		return nullptr;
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

static sp_status xml_parse(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(in[0]);
	yyjson_val *value = yyjson_doc_get_root(doc);
	const char *text = yyjson_get_str(value);
	size_t size = yyjson_get_len(value);
	xmlDocPtr xml = parse_xml(text, size);
	sp_status status =
		xml ? sp_emit_string(emit, context, 0, "xml", text, size)
		    : sp_fail(diag, "invalid XML or forbidden document type");
	xmlFreeDoc(xml);
	yyjson_doc_free(doc);
	return status;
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

static sp_status xpath_prepare(void **state, sp_value settings,
	const sp_value *, size_t, sp_diagnostic *diag)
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

static sp_status xpath(void *state, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	const auto *select = static_cast<const selection *>(state);
	yyjson_doc *doc = sp_parse(in[0]);
	yyjson_val *value = yyjson_doc_get_root(doc);
	xmlDocPtr xml = parse_xml(yyjson_get_str(value), yyjson_get_len(value));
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
		status = text ? sp_emit_string(emit, context, 0, "text",
					reinterpret_cast<char *>(text),
					xmlStrlen(text))
			      : sp_fail(diag, "could not convert XPath result "
					      "to text");
		xmlFree(text);
	}
	xmlXPathFreeObject(result);
	xmlXPathFreeContext(xp);
	xmlFreeDoc(xml);
	yyjson_doc_free(doc);
	return status;
}

static sp_status cot_xml(const sp_value *in, sp_emit emit, void *context,
	sp_diagnostic *diag, bool normalize)
{
	yyjson_doc *doc = sp_parse(in[0]);
	yyjson_val *value = yyjson_doc_get_root(doc);
	const char *text = yyjson_get_str(value);
	size_t size = yyjson_get_len(value);
	xmlDocPtr xml = parse_xml(text, size);
	cot_decoded_event *event = nullptr;
	cot_diagnostic detail = {};
	sp_status status = SP_ERROR;
	if (!xml) {
		sp_fail(diag, "invalid CoT XML or forbidden document type");
	} else {
		cot_status code = cot_decode_ex(COT_FORMAT_XML,
			reinterpret_cast<const uint8_t *>(text), size, &event,
			&detail);
		if (code != COT_STATUS_OK) {
			sp_fail(diag, "CoT: %s%s%s", cot_status_string(code),
				detail.path ? " at " : "",
				detail.path ? detail.path : "");
		} else if (normalize) {
			cot_buffer output = {};
			code = cot_encode(COT_FORMAT_XML,
				cot_decoded_event_get(event), &output);
			status = code == COT_STATUS_OK
					 ? sp_emit_string(emit, context, 0,
						   "xml",
						   reinterpret_cast<char *>(
							   output.data),
						   output.size)
					 : sp_fail(diag, "CoT: %s",
						   cot_status_string(code));
			cot_buffer_destroy(&output);
		} else {
			status = sp_emit_string(
				emit, context, 0, "xml", text, size);
		}
	}
	cot_decoded_event_destroy(event);
	xmlFreeDoc(xml);
	yyjson_doc_free(doc);
	return status;
}

static sp_status cot_validate(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return cot_xml(in, emit, context, diag, false);
}

static sp_status cot_normalize(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	return cot_xml(in, emit, context, diag, true);
}

static sp_status tak_datagram(void *, uint64_t, const sp_value *in, size_t,
	sp_emit emit, void *context, sp_diagnostic *diag)
{
	yyjson_doc *doc = sp_parse(in[0]);
	uint8_t *bytes;
	size_t size;
	bool valid = sp_unhex(yyjson_doc_get_root(doc), &bytes, &size);
	yyjson_doc_free(doc);
	if (!valid)
		return sp_fail(diag, "invalid datagram octets");
	tg_message message = {};
	tg_status code = tg_datagram_decode(
		TG_DATAGRAM_AUTO, {bytes, size}, 0, nullptr, &message);
	free(bytes);
	tg_buffer xml = {};
	tg_normalize_report report = {};
	if (code == TG_OK)
		code = tg_normalize(message.encoding,
			{message.bytes.data, message.bytes.size},
			TG_PRESERVE_OPAQUE, nullptr, &xml, &report);
	sp_status status = SP_OK;
	if (code == TG_OK)
		status = sp_emit_string(emit, context, 0, "xml",
			reinterpret_cast<char *>(xml.data), xml.size);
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

sp_status sp_xml_register(const sp_host_v1 *host)
{
#if LIBXML_VERSION < 21400
	/* The runner owns this process and uses the loader for every parse. */
	xmlInitParser();
	xmlSetExternalEntityLoader(deny_entity);
#endif
	return sp_register(host, actions, SP_COUNT(actions));
}
