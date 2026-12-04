/**************************************************************************/
/*  pipeline_hash_map_rd.h                                                */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "core/object/worker_thread_pool.h"
#include "core/os/mutex.h"
#include "core/profiling/loading_trace.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/rb_map.h"
#include "core/templates/rb_set.h"
#include "core/templates/rid.h"
#include "core/templates/vector.h"
#include "servers/rendering/renderer_rd/pipeline_compilation_scheduler.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_enums.h"

#define PRINT_PIPELINE_COMPILATION_KEYS 0

// PIPELINE_SOURCE_DRAW means the pipeline was missing when a draw needed it, i.e. warm-up
// failed to predict it. Recording the source is what makes that measurable.
_FORCE_INLINE_ const char *pipeline_source_name(RSE::PipelineSource p_source) {
	switch (p_source) {
		case RSE::PIPELINE_SOURCE_CANVAS:
			return "CANVAS";
		case RSE::PIPELINE_SOURCE_MESH:
			return "MESH";
		case RSE::PIPELINE_SOURCE_SURFACE:
			return "SURFACE";
		case RSE::PIPELINE_SOURCE_DRAW:
			return "DRAW";
		case RSE::PIPELINE_SOURCE_SPECIALIZATION:
			return "SPECIALIZATION";
		case RSE::PIPELINE_SOURCE_WARMUP:
			return "WARMUP";
		default:
			return "UNKNOWN";
	}
}

template <typename Key, typename CreationClass, typename CreationFunction>
class PipelineHashMapRD : public PipelineCompilationSource {
private:
	CreationClass *creation_object = nullptr;
	CreationFunction creation_function = nullptr;
	Mutex *compilations_mutex = nullptr;
	uint32_t *compilations = nullptr;
	struct PipelineEntry {
		RID pipeline;
		bool drawn = false;
	};
	RBMap<uint32_t, PipelineEntry> hash_map;
	LocalVector<Pair<uint32_t, RID>> compiled_queue;
	Mutex compiled_queue_mutex;
	RBSet<uint32_t> compilation_set;
	HashMap<uint32_t, WorkerThreadPool::TaskID> compilation_tasks;
	mutable Mutex local_mutex;

	struct Deferred {
		Key key;
		uint32_t hash = 0;
	};

	// Compilations registered but not yet handed to the pool; the scheduler releases them a few at
	// a time and reaps them without waiting. Ubershader pipelines go in the priority queue: they
	// are the fallback a draw falls back *to*, so until one exists the draw has to compile it
	// inline and stall the frame.
	LocalVector<Deferred> deferred;
	LocalVector<Deferred> deferred_priority;

	bool _add_new_pipelines_to_map() {
		thread_local Vector<uint32_t> hashes_added;
		hashes_added.clear();

		{
			MutexLock lock(compiled_queue_mutex);
			for (const Pair<uint32_t, RID> &pair : compiled_queue) {
				if (hash_map.find(pair.first) != nullptr) {
					// A blocked draw already compiled this key inline; the queued task raced it and
					// produced a duplicate that was never handed out.
					if (pair.second.is_valid()) {
						RD::get_singleton()->free_rid(pair.second);
					}
					continue;
				}

				hash_map[pair.first] = { pair.second, false };
				hashes_added.push_back(pair.first);
			}

			compiled_queue.clear();
		}

		{
			MutexLock local_lock(local_mutex);
			for (uint32_t hash : hashes_added) {
				HashMap<uint32_t, WorkerThreadPool::TaskID>::Iterator task_it = compilation_tasks.find(hash);
				if (task_it != compilation_tasks.end()) {
					compilation_tasks.remove(task_it);
				}
			}
		}

		return !hashes_added.is_empty();
	}

	void _wait_for_all_pipelines() {
		thread_local LocalVector<WorkerThreadPool::TaskID> tasks_to_wait;
		tasks_to_wait.clear();
		{
			MutexLock local_lock(local_mutex);
			for (KeyValue<uint32_t, WorkerThreadPool::TaskID> key_value : compilation_tasks) {
				tasks_to_wait.push_back(key_value.value);
			}
		}

		if (tasks_to_wait.is_empty()) {
			return;
		}

		// Joining every outstanding compile. Cold, this is tens of seconds of main-thread stall,
		// so it must be visible in a trace rather than showing up as an unexplained frame gap.
		LoadingTraceSpan _lt_wait(LT_PSO_WAIT, "clear_pipelines");
		_lt_wait.args((uint32_t)tasks_to_wait.size());
		for (WorkerThreadPool::TaskID task_id : tasks_to_wait) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(task_id);
		}
	}

	// Compile on the calling thread. Waiting for the queued task instead can stall for seconds,
	// because it sits behind every pipeline the loading meshes have already submitted.
	bool _compile_pipeline_inline(const Key &p_key, uint32_t p_key_hash, RSE::PipelineSource p_source) {
		DEV_ASSERT((creation_object != nullptr) && (creation_function != nullptr) && "Creation object and function was not set before attempting to compile a pipeline.");

		bool newly_submitted = false;
		{
			MutexLock local_lock(local_mutex);
			if (!compilation_set.has(p_key_hash)) {
				compilation_set.insert(p_key_hash);
				newly_submitted = true;

				if (compilations_mutex != nullptr) {
					MutexLock compilations_lock(*compilations_mutex);
					compilations[p_source]++;
				}

				if (unlikely(LoadingTrace::is_armed())) {
					LoadingTrace::instant(LT_PSO_SUBMIT, pipeline_source_name(p_source), String(), p_key_hash);
				}
			}
		}

		(creation_object->*creation_function)(p_key);
		return newly_submitted;
	}

	// Drops a key the scheduler is still holding, because the caller is about to build it here.
	// Leaving it queued would have a later batch compile the same pipeline a second time, only for
	// the duplicate to be freed on arrival.
	void _discard_deferred(uint32_t p_key_hash) {
		MutexLock local_lock(local_mutex);
		Key unused;
		_take_deferred(p_key_hash, unused);
	}

	// Claims a key the scheduler has not released yet, so the caller can build it now. Caller
	// holds local_mutex.
	bool _take_deferred(uint32_t p_key_hash, Key &r_key) {
		for (LocalVector<Deferred> *queue : { &deferred_priority, &deferred }) {
			for (uint32_t i = 0; i < queue->size(); i++) {
				if ((*queue)[i].hash == p_key_hash) {
					r_key = (*queue)[i].key;
					queue->remove_at_unordered(i);
					return true;
				}
			}
		}
		return false;
	}

public:
	void add_compiled_pipeline(uint32_t p_hash, RID p_pipeline) {
		compiled_queue_mutex.lock();
		compiled_queue.push_back({ p_hash, p_pipeline });
		compiled_queue_mutex.unlock();
	}

	// Start compilation of a pipeline ahead of time in the background. Returns true if the compilation was started, false if it wasn't required. Source is only used for collecting statistics.
	bool compile_pipeline(const Key &p_key, uint32_t p_key_hash, RSE::PipelineSource p_source, bool p_high_priority) {
		DEV_ASSERT((creation_object != nullptr) && (creation_function != nullptr) && "Creation object and function was not set before attempting to compile a pipeline.");

		MutexLock local_lock(local_mutex);
		if (compilation_set.has(p_key_hash)) {
			// Check if the pipeline was already submitted.
			return false;
		}

		// Record the pipeline as submitted, a task can't be started for it again.
		compilation_set.insert(p_key_hash);

		if (compilations_mutex != nullptr) {
			MutexLock compilations_lock(*compilations_mutex);
			compilations[p_source]++;
		}

#if PRINT_PIPELINE_COMPILATION_KEYS
		String source_name = "UNKNOWN";
		switch (p_source) {
			case RSE::PIPELINE_SOURCE_CANVAS:
				source_name = "CANVAS";
				break;
			case RSE::PIPELINE_SOURCE_WARMUP:
				source_name = "WARMUP";
				break;
			case RSE::PIPELINE_SOURCE_MESH:
				source_name = "MESH";
				break;
			case RSE::PIPELINE_SOURCE_SURFACE:
				source_name = "SURFACE";
				break;
			case RSE::PIPELINE_SOURCE_DRAW:
				source_name = "DRAW";
				break;
			case RSE::PIPELINE_SOURCE_SPECIALIZATION:
				source_name = "SPECIALIZATION";
				break;
		}

		print_line("HASH:", p_key_hash, "SOURCE:", source_name);
#endif

		if (unlikely(LoadingTrace::is_armed())) {
			LoadingTrace::instant(LT_PSO_SUBMIT, pipeline_source_name(p_source), String(), p_key_hash);
		}

		if (PipelineCompilationScheduler::is_enabled()) {
			// Hand it to the scheduler instead. Compiling while a frame renders stalls the driver,
			// so batches are released between frames.
			Deferred entry;
			entry.key = p_key;
			entry.hash = p_key_hash;
			// p_high_priority is set for ubershader pipelines at the submission sites.
			if (p_high_priority) {
				deferred_priority.push_back(entry);
			} else {
				deferred.push_back(entry);
			}
			return true;
		}

		// Queue a background compilation task.
		WorkerThreadPool::TaskID task_id = WorkerThreadPool::get_singleton()->add_template_task(creation_object, creation_function, p_key, p_high_priority, "PipelineCompilation");
		compilation_tasks.insert(p_key_hash, task_id);
		return true;
	}

	void wait_for_pipeline(uint32_t p_key_hash) {
		WorkerThreadPool::TaskID task_id_to_wait = WorkerThreadPool::INVALID_TASK_ID;
		Key deferred_key;
		bool compile_here = false;

		{
			MutexLock local_lock(local_mutex);
			if (!compilation_set.has(p_key_hash)) {
				// The pipeline was never submitted, we can't wait for it.
				return;
			}

			HashMap<uint32_t, WorkerThreadPool::TaskID>::Iterator task_it = compilation_tasks.find(p_key_hash);
			if (task_it != compilation_tasks.end()) {
				// Wait for and remove the compilation task if it exists.
				task_id_to_wait = task_it->value;
				compilation_tasks.remove(task_it);
			} else {
				// No task yet means the scheduler is still holding the key: batches are only
				// released between frames. Returning here would report the pipeline as ready and
				// leave its first draw to compile it inside a frame.
				compile_here = _take_deferred(p_key_hash, deferred_key);
			}
		}

		if (compile_here) {
			LoadingTraceSpan _lt_wait(LT_PSO_WAIT, "pipeline_deferred");
			_lt_wait.args(p_key_hash);
			(creation_object->*creation_function)(deferred_key);
			return;
		}

		if (task_id_to_wait != WorkerThreadPool::INVALID_TASK_ID) {
			LoadingTraceSpan _lt_wait(LT_PSO_WAIT, "pipeline");
			_lt_wait.args(p_key_hash);
			WorkerThreadPool::get_singleton()->wait_for_task_completion(task_id_to_wait);
		}
	}

	// Retrieve a pipeline. It'll return an empty pipeline if it's not available yet, but it'll be guaranteed to succeed if 'wait for compilation' is true and stall as necessary. Source is just an optional number to aid debugging.
	RID get_pipeline(const Key &p_key, uint32_t p_key_hash, bool p_wait_for_compilation, RSE::PipelineSource p_source, bool *r_submitted = nullptr, bool *r_first_draw = nullptr) {
		typename RBMap<uint32_t, PipelineEntry>::Element *e = hash_map.find(p_key_hash);

		if (e == nullptr) {
			// Check if there's any new pipelines that need to be added and try again. This method triggers a mutex lock.
			if (_add_new_pipelines_to_map()) {
				e = hash_map.find(p_key_hash);
			}
		}

		if (e == nullptr) {
			if (p_wait_for_compilation) {
				// Callers of the waiting form have no fallback left, so a draw is blocked on this
				// pipeline: build it here rather than wait for the next inter-frame batch.
				_discard_deferred(p_key_hash);
				const bool newly_submitted = _compile_pipeline_inline(p_key, p_key_hash, p_source);
				if (r_submitted != nullptr && newly_submitted) {
					*r_submitted = true;
				}
				_add_new_pipelines_to_map();

				e = hash_map.find(p_key_hash);
				if (e != nullptr) {
					if (!e->value().drawn) {
						e->value().drawn = true;
						if (r_first_draw != nullptr) {
							*r_first_draw = true;
						}
					}
					return e->value().pipeline;
				} else {
					// Pipeline could not be compiled due to an internal error. Store an empty RID so compilation is not attempted again.
					hash_map[p_key_hash] = { RID(), false };
					return RID();
				}
			} else {
				// Request compilation. The method will ignore the request if it's already being compiled.
				const bool newly_submitted = compile_pipeline(p_key, p_key_hash, p_source, false);
				if (r_submitted != nullptr && newly_submitted) {
					*r_submitted = true;
				}
				return RID();
			}
		} else {
			if (unlikely(!e->value().drawn)) {
				e->value().drawn = true;
				if (r_first_draw != nullptr) {
					*r_first_draw = true;
				}
			}
			return e->value().pipeline;
		}
	}

	// Delete all cached pipelines. Can stall if background compilation is in progress.
	void clear_pipelines() {
		{
			// Anything still deferred targets pipelines that are about to be discarded.
			MutexLock local_lock(local_mutex);
			deferred.clear();
		}
		_wait_for_all_pipelines();
		_add_new_pipelines_to_map();

		for (KeyValue<uint32_t, PipelineEntry> entry : hash_map) {
			RD::get_singleton()->free_rid(entry.value.pipeline);
		}

		hash_map.clear();
		compilation_set.clear();
	}

	// Set the external pipeline compilations array to increase the counters on every time a pipeline is compiled.
	void set_compilations(uint32_t *p_compilations, Mutex *p_compilations_mutex) {
		compilations = p_compilations;
		compilations_mutex = p_compilations_mutex;
	}

	void set_creation_object_and_function(CreationClass *p_creation_object, CreationFunction p_creation_function) {
		creation_object = p_creation_object;
		creation_function = p_creation_function;
	}

	uint32_t pending_pipelines() const override {
		// Mesh loads submit from resource-loader threads, so the queues move while the scheduler
		// polls this.
		MutexLock local_lock(local_mutex);
		return deferred.size() + deferred_priority.size();
	}

	uint32_t submit_pending_pipelines(uint32_t p_max) override {
		uint32_t started = 0;
		MutexLock local_lock(local_mutex);
		while (started < p_max) {
			LocalVector<Deferred> &queue = deferred_priority.is_empty() ? deferred : deferred_priority;
			if (queue.is_empty()) {
				break;
			}

			const Deferred entry = queue[queue.size() - 1];
			queue.remove_at(queue.size() - 1);
			// High priority, because the pool caps low-priority tasks at
			// CLAMP(threads * 0.3, 1, threads - 1) - one single thread on a 6-worker machine,
			// which serialised the whole warm-up. Workers are left free by the in-flight cap
			// instead, which is the thing resource loading actually needs.
			WorkerThreadPool::TaskID task_id = WorkerThreadPool::get_singleton()->add_template_task(creation_object, creation_function, entry.key, true, "PipelineCompilation");
			compilation_tasks.insert(entry.hash, task_id);
			started++;
		}
		return started;
	}

	uint32_t in_flight_pipelines() const override {
		MutexLock local_lock(local_mutex);
		return compilation_tasks.size();
	}

	uint32_t harvest_pipelines() override {
		WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
		// wait_for_task_completion() frees the ID, so a task may only be reaped by whoever
		// removed it from compilation_tasks: wait_for_pipeline() takes ownership the same way
		// when a draw needs one early, and then it is simply not here to reap.
		thread_local LocalVector<WorkerThreadPool::TaskID> finished;
		finished.clear();
		{
			MutexLock local_lock(local_mutex);
			for (HashMap<uint32_t, WorkerThreadPool::TaskID>::Iterator it = compilation_tasks.begin(); it != compilation_tasks.end();) {
				HashMap<uint32_t, WorkerThreadPool::TaskID>::Iterator current = it;
				++it;
				if (pool->is_task_completed(current->value)) {
					finished.push_back(current->value);
					compilation_tasks.remove(current);
				}
			}
		}

		for (WorkerThreadPool::TaskID task_id : finished) {
			pool->wait_for_task_completion(task_id);
		}
		return finished.size();
	}

	PipelineHashMapRD() {
		PipelineCompilationScheduler::register_source(this);
	}

	~PipelineHashMapRD() {
		PipelineCompilationScheduler::unregister_source(this);
		clear_pipelines();
	}
};
