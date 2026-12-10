#ifndef STREAM_PIPELINE_LATTICE_ITERATOR_H
#define STREAM_PIPELINE_LATTICE_ITERATOR_H

#include <stream_pipeline/plugin.h>

/* Register the child producers after registering lattice.message. */
sp_status lattice_iterator_register(const sp_host_v5 *host);

#endif
