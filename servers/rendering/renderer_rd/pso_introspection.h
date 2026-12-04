/**************************************************************************/
/*  pso_introspection.h                                                   */
/**************************************************************************/

#pragma once

#include "core/os/mutex.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "servers/rendering/renderer_rd/pso_record.h"

// Runtime registry of compiled forward-clustered PSOs for the F11 PSO analyzer.
class PSOIntrospection {
public:
	static void note_submitted(const PSORecord::Rec &p_rec, uint32_t p_pipeline_hash, const String &p_shader_path, uint8_t p_source);
	static void note_compiled(uint64_t p_shader_hash, uint32_t p_pipeline_hash, const String &p_shader_path, uint64_t p_elapsed_us);
	static void note_drawn(uint64_t p_shader_hash, uint32_t p_pipeline_hash);

	static Dictionary get_live_stats();
	static Array get_shader_summaries();
	static Array get_shader_pipelines(uint64_t p_shader_hash);
	static Array get_recent_misses(uint64_t p_since_seq);

private:
	struct PipelineEntry {
		PSORecord::Rec rec;
		uint32_t pipeline_hash = 0;
		uint8_t source = 0;
		uint64_t compile_time_us = 0;
		uint64_t submit_seq = 0;
		uint64_t submit_msec = 0;
		bool has_rec = false;
		bool compiled = false;
		bool drawn = false;
	};

	struct ShaderBucket {
		uint64_t shader_hash = 0;
		String path;
		HashMap<uint32_t, uint32_t> index_by_hash;
		LocalVector<PipelineEntry> pipelines;
	};

	struct MissRef {
		uint64_t shader_hash = 0;
		uint32_t pipeline_hash = 0;
		uint64_t seq = 0;
	};

	static constexpr uint32_t MAX_MISS_LOG = 4096;

	static Mutex mutex;
	static HashMap<uint64_t, ShaderBucket> shaders;
	static LocalVector<MissRef> misses;
	static uint64_t next_seq;

	static PipelineEntry &_upsert_entry(uint64_t p_shader_hash, uint32_t p_pipeline_hash, const String &p_shader_path);
	static Dictionary _entry_to_dict(const PipelineEntry &p_entry);
};
