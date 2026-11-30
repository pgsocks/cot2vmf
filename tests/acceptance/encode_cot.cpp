#include <cot/cot.h>

#include <cstdio>
#include <cstring>

int main()
{
	char xml[65536];
	size_t size = fread(xml, 1, sizeof(xml), stdin);
	if (ferror(stdin) || !feof(stdin))
		return 1;
	cot_decoded_event *event = nullptr;
	cot_status status = cot_decode(COT_FORMAT_XML,
		reinterpret_cast<const uint8_t *>(xml), size, &event);
	if (status != COT_STATUS_OK)
		return 1;
	cot_buffer bytes = {};
	status = cot_encode(
		COT_FORMAT_PROTOBUF, cot_decoded_event_get(event), &bytes);
	bool good = status == COT_STATUS_OK &&
		    fwrite(bytes.data, 1, bytes.size, stdout) == bytes.size;
	cot_buffer_destroy(&bytes);
	cot_decoded_event_destroy(event);
	return good ? 0 : 1;
}
