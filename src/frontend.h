#ifndef STREAM_PIPELINE_FRONTEND_H
#define STREAM_PIPELINE_FRONTEND_H

#include <stream_pipeline/runtime.h>

#include <signal.h>

int sp_serve(sp_runtime *runtime, const char *path, unsigned port,
	volatile sig_atomic_t *stop);

#endif
