/**************************************************************************/
/*  render_forward_clustered_pso.h                                        */
/**************************************************************************/

#pragma once

#include "scene_shader_forward_clustered.h"

namespace RendererSceneRenderImplementation {

// Record/replay of the pipelines this renderer actually draws with. See pso_record.h for why a
// pipeline is stored as the inputs that produce its key rather than as the key itself.
class RenderForwardClusteredPSO {
public:
	static void record(SceneShaderForwardClustered::ShaderData *p_shader,
			const SceneShaderForwardClustered::ShaderData::PipelineKey &p_key, uint64_t p_surface_format,
			bool p_instanced, bool p_motion_vectors, bool p_point_size);

	static void note_submitted(SceneShaderForwardClustered::ShaderData *p_shader,
			const SceneShaderForwardClustered::ShaderData::PipelineKey &p_key, uint32_t p_pipeline_hash,
			uint64_t p_surface_format, bool p_instanced, bool p_motion_vectors, bool p_point_size,
			RSE::PipelineSource p_source);
	static void note_compiled(uint64_t p_shader_hash, uint32_t p_pipeline_hash, const String &p_shader_path, uint64_t p_elapsed_us);
	static void note_drawn(SceneShaderForwardClustered::ShaderData *p_shader, uint32_t p_pipeline_hash);

	static void init();
};

} // namespace RendererSceneRenderImplementation
