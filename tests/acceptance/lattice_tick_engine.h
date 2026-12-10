#ifndef STREAM_PIPELINE_LATTICE_TICK_ENGINE_H
#define STREAM_PIPELINE_LATTICE_TICK_ENGINE_H

#include <grpc/event_engine/event_engine.h>

#include <memory>

/* The fixture creates, drives, and reports the engine on the runner thread.
 * SDK threads may enqueue or cancel work while the engine is live.
 */
std::shared_ptr<grpc_event_engine::experimental::EventEngine>
lattice_tick_engine_create();
void lattice_tick_engine_step();
bool lattice_tick_engine_report();

#endif
