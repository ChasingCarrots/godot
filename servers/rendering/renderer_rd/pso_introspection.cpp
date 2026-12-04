/**************************************************************************/
/*  pso_introspection.cpp                                                 */
/**************************************************************************/

#include "pso_introspection.h"

#include "core/os/os.h"
#include "core/templates/hash_set.h"
#include "servers/rendering/rendering_server_enums.h"

Mutex PSOIntrospection::mutex;
HashMap<uint64_t, PSOIntrospection::ShaderBucket> PSOIntrospection::shaders;
LocalVector<PSOIntrospection::MissRef> PSOIntrospection::misses;
uint64_t PSOIntrospection::next_seq = 0;

PSOIntrospection::PipelineEntry &PSOIntrospection::_upsert_entry(uint64_t p_shader_hash, uint32_t p_pipeline_hash, const String &p_shader_path) {
	ShaderBucket *bucket = shaders.getptr(p_shader_hash);
	if (bucket == nullptr) {
		ShaderBucket created;
		created.shader_hash = p_shader_hash;
		created.path = p_shader_path;
		shaders.insert(p_shader_hash, created);
		bucket = shaders.getptr(p_shader_hash);
	} else if (bucket->path.is_empty() && !p_shader_path.is_empty()) {
		bucket->path = p_shader_path;
	}

	uint32_t *idx = bucket->index_by_hash.getptr(p_pipeline_hash);
	if (idx != nullptr) {
		return bucket->pipelines[*idx];
	}

	const uint32_t new_idx = bucket->pipelines.size();
	PipelineEntry entry;
	entry.rec.shader_hash = p_shader_hash;
	entry.pipeline_hash = p_pipeline_hash;
	bucket->pipelines.push_back(entry);
	bucket->index_by_hash.insert(p_pipeline_hash, new_idx);
	return bucket->pipelines[new_idx];
}

void PSOIntrospection::note_submitted(const PSORecord::Rec &p_rec, uint32_t p_pipeline_hash, const String &p_shader_path, uint8_t p_source) {
	MutexLock lock(mutex);
	PipelineEntry &entry = _upsert_entry(p_rec.shader_hash, p_pipeline_hash, p_shader_path);
	if (entry.has_rec) {
		return;
	}

	entry.rec = p_rec;
	entry.pipeline_hash = p_pipeline_hash;
	entry.source = p_source;
	entry.has_rec = true;
	if (entry.submit_seq == 0) {
		entry.submit_seq = ++next_seq;
		entry.submit_msec = OS::get_singleton()->get_ticks_msec();
	}
	if (p_source == RSE::PIPELINE_SOURCE_DRAW) {
		entry.drawn = true;
	}
	if ((p_source == RSE::PIPELINE_SOURCE_DRAW || p_source == RSE::PIPELINE_SOURCE_SPECIALIZATION) && misses.size() < MAX_MISS_LOG) {
		misses.push_back({ p_rec.shader_hash, p_pipeline_hash, entry.submit_seq });
	}
}

void PSOIntrospection::note_compiled(uint64_t p_shader_hash, uint32_t p_pipeline_hash, const String &p_shader_path, uint64_t p_elapsed_us) {
	MutexLock lock(mutex);
	PipelineEntry &entry = _upsert_entry(p_shader_hash, p_pipeline_hash, p_shader_path);
	entry.compiled = true;
	entry.compile_time_us = p_elapsed_us;
	if (entry.submit_seq == 0) {
		entry.submit_seq = ++next_seq;
		entry.submit_msec = OS::get_singleton()->get_ticks_msec();
	}
}

void PSOIntrospection::note_drawn(uint64_t p_shader_hash, uint32_t p_pipeline_hash) {
	MutexLock lock(mutex);
	ShaderBucket *bucket = shaders.getptr(p_shader_hash);
	if (bucket == nullptr) {
		return;
	}
	uint32_t *idx = bucket->index_by_hash.getptr(p_pipeline_hash);
	if (idx != nullptr) {
		bucket->pipelines[*idx].drawn = true;
	}
}

Dictionary PSOIntrospection::_entry_to_dict(const PipelineEntry &p_entry) {
	Dictionary d;
	d["pipeline_hash"] = int64_t(p_entry.pipeline_hash);
	d["surface_format"] = int64_t(p_entry.rec.surface_format);
	d["fb"] = int(p_entry.rec.fb);
	d["color_pass_flags"] = int(p_entry.rec.color_pass_flags);
	d["spec_0"] = int64_t(p_entry.rec.spec_0);
	d["spec_1"] = int64_t(p_entry.rec.spec_1);
	d["spec_2"] = int64_t(p_entry.rec.spec_2);
	d["cull_mode"] = int(p_entry.rec.cull_mode);
	d["primitive"] = int(p_entry.rec.primitive);
	d["version"] = int(p_entry.rec.version);
	d["instanced"] = p_entry.rec.instanced != 0;
	d["motion_vectors"] = p_entry.rec.motion_vectors != 0;
	d["point_size"] = p_entry.rec.point_size != 0;
	d["wireframe"] = p_entry.rec.wireframe != 0;
	d["ubershader"] = p_entry.rec.ubershader != 0;
	d["source"] = int(p_entry.source);
	d["compile_time_ms"] = double(p_entry.compile_time_us) / 1000.0;
	d["seq"] = int64_t(p_entry.submit_seq);
	d["submit_msec"] = int64_t(p_entry.submit_msec);
	d["has_rec"] = p_entry.has_rec;
	d["compiled"] = p_entry.compiled;
	d["drawn"] = p_entry.drawn;
	return d;
}

Dictionary PSOIntrospection::get_live_stats() {
	uint64_t seq = 0;
	uint32_t tracked_shaders = 0;
	uint32_t tracked_pipelines = 0;
	uint32_t drawn_pipelines = 0;
	uint32_t miss_count = 0;
	uint64_t total_compile_us = 0;

	{
		MutexLock lock(mutex);
		seq = next_seq;
		tracked_shaders = shaders.size();
		miss_count = misses.size();
		for (const KeyValue<uint64_t, ShaderBucket> &kv : shaders) {
			for (const PipelineEntry &e : kv.value.pipelines) {
				tracked_pipelines++;
				if (e.drawn) {
					drawn_pipelines++;
				}
				total_compile_us += e.compile_time_us;
			}
		}
	}

	Dictionary d;
	d["seq"] = int64_t(seq);
	d["armed"] = PSORecord::is_armed();
	d["recorded"] = int64_t(PSORecord::recorded_count());
	d["recorded_shaders"] = int64_t(PSORecord::shader_count());
	d["dropped_fb"] = int64_t(PSORecord::dropped_count());
	d["tracked_shaders"] = int64_t(tracked_shaders);
	d["tracked_pipelines"] = int64_t(tracked_pipelines);
	d["drawn_pipelines"] = int64_t(drawn_pipelines);
	d["total_compile_ms"] = double(total_compile_us) / 1000.0;
	d["misses"] = int64_t(miss_count);
	return d;
}

Array PSOIntrospection::get_shader_summaries() {
	MutexLock lock(mutex);
	Array result;

	for (const KeyValue<uint64_t, ShaderBucket> &kv : shaders) {
		const ShaderBucket &bucket = kv.value;
		uint32_t total = bucket.pipelines.size();
		uint32_t compiled = 0;
		uint32_t drawn = 0;
		uint32_t warmup = 0;
		uint32_t mesh = 0;
		uint32_t surface = 0;
		uint32_t draw = 0;
		uint32_t specialization = 0;
		uint32_t dropped_fb = 0;
		uint64_t compile_us = 0;
		uint64_t max_compile_us = 0;
		uint64_t max_seq = 0;

		HashSet<uint64_t> formats;
		HashSet<uint32_t> fbs;
		HashSet<uint8_t> culls;
		HashSet<uint8_t> versions;
		HashSet<uint64_t> specs;

		for (const PipelineEntry &e : bucket.pipelines) {
			if (e.compiled) {
				compiled++;
			}
			if (e.drawn) {
				drawn++;
			}
			compile_us += e.compile_time_us;
			if (e.compile_time_us > max_compile_us) {
				max_compile_us = e.compile_time_us;
			}
			if (e.submit_seq > max_seq) {
				max_seq = e.submit_seq;
			}

			if (e.has_rec) {
				switch (e.source) {
					case RSE::PIPELINE_SOURCE_WARMUP:
						warmup++;
						break;
					case RSE::PIPELINE_SOURCE_MESH:
						mesh++;
						break;
					case RSE::PIPELINE_SOURCE_SURFACE:
						surface++;
						break;
					case RSE::PIPELINE_SOURCE_DRAW:
						draw++;
						break;
					case RSE::PIPELINE_SOURCE_SPECIALIZATION:
						specialization++;
						break;
					default:
						break;
				}
				formats.insert(e.rec.surface_format);
				fbs.insert(e.rec.fb);
				culls.insert(e.rec.cull_mode);
				versions.insert(e.rec.version);
				const uint64_t spec_key = (uint64_t(e.rec.spec_0) << 32) | uint64_t(e.rec.spec_1 ^ (e.rec.spec_2 << 16));
				specs.insert(spec_key);
				if ((e.rec.fb & 0xF) == PSORecord::FB_MAX) {
					dropped_fb++;
				}
			}
		}

		Dictionary d;
		d["shader_hash"] = int64_t(bucket.shader_hash);
		d["path"] = bucket.path;
		d["total"] = int(total);
		d["compiled"] = int(compiled);
		d["drawn"] = int(drawn);
		d["warmup"] = int(warmup);
		d["mesh"] = int(mesh);
		d["surface"] = int(surface);
		d["draw"] = int(draw);
		d["specialization"] = int(specialization);
		d["dropped_fb"] = int(dropped_fb);
		d["compile_time_ms"] = double(compile_us) / 1000.0;
		d["max_compile_ms"] = double(max_compile_us) / 1000.0;
		d["max_seq"] = int64_t(max_seq);
		d["distinct_formats"] = int(formats.size());
		d["distinct_fbs"] = int(fbs.size());
		d["distinct_culls"] = int(culls.size());
		d["distinct_versions"] = int(versions.size());
		d["distinct_specs"] = int(specs.size());
		result.push_back(d);
	}

	return result;
}

Array PSOIntrospection::get_shader_pipelines(uint64_t p_shader_hash) {
	MutexLock lock(mutex);
	Array result;
	const ShaderBucket *bucket = shaders.getptr(p_shader_hash);
	if (bucket == nullptr) {
		return result;
	}
	for (const PipelineEntry &e : bucket->pipelines) {
		result.push_back(_entry_to_dict(e));
	}
	return result;
}

Array PSOIntrospection::get_recent_misses(uint64_t p_since_seq) {
	MutexLock lock(mutex);
	Array result;
	for (const MissRef &ref : misses) {
		if (ref.seq <= p_since_seq) {
			continue;
		}
		const ShaderBucket *bucket = shaders.getptr(ref.shader_hash);
		if (bucket == nullptr) {
			continue;
		}
		const uint32_t *idx = bucket->index_by_hash.getptr(ref.pipeline_hash);
		if (idx == nullptr) {
			continue;
		}
		Dictionary d = _entry_to_dict(bucket->pipelines[*idx]);
		d["shader_hash"] = int64_t(ref.shader_hash);
		d["shader_path"] = bucket->path;
		result.push_back(d);
	}
	return result;
}
