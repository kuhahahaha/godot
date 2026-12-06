/**************************************************************************/
/*  test_mobile_native_pass_selection.cpp                                 */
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

#include "core/io/dir_access.h"
#include "core/os/os.h"
#include "modules/modules_enabled.gen.h"
#include "servers/rendering/renderer_rd/forward_mobile/render_forward_mobile.h"
#include "servers/rendering/renderer_rd/storage_rd/particles_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"
#include "tests/test_macros.h"

#if defined(METAL_ENABLED) && defined(MACOS_ENABLED)
#include "drivers/metal/rendering_context_driver_metal.h"
#endif

#include <cstdio>

TEST_FORCE_LINK(test_mobile_native_pass_selection)

namespace TestProductionRequest {
void wave_g_settle_transfer_workers(RenderingDevice *p_rd);
} // namespace TestProductionRequest

namespace RendererSceneRenderImplementation {

class TestMobileNativePassSelection {
public:
	static void non_color_versions() {
		using Renderer = RenderForwardMobile;
		using Shader = SceneShaderForwardMobile;
		struct Row {
			Renderer::PassMode mode;
			Shader::ShaderVersion mono;
			Shader::ShaderVersion multiview;
			bool supports_multiview;
		};
		const Row rows[] = {
			{ Renderer::PASS_MODE_SHADOW, Shader::SHADER_VERSION_SHADOW_PASS, Shader::SHADER_VERSION_SHADOW_PASS_MULTIVIEW, true },
			{ Renderer::PASS_MODE_SHADOW_DP, Shader::SHADER_VERSION_SHADOW_PASS_DP, Shader::SHADER_VERSION_MAX, false },
			{ Renderer::PASS_MODE_DEPTH_MATERIAL, Shader::SHADER_VERSION_DEPTH_PASS_WITH_MATERIAL, Shader::SHADER_VERSION_MAX, false },
			// The original motion pass always uses this version, including mono.
			{ Renderer::PASS_MODE_MOTION_VECTORS, Shader::SHADER_VERSION_MOTION_VECTORS_MULTIVIEW, Shader::SHADER_VERSION_MOTION_VECTORS_MULTIVIEW, true },
		};
		for (const Row &row : rows) {
			for (uint32_t views : { 0u, 1u, 2u }) {
				for (bool defer_fog : { false, true }) {
					Renderer::NativePassSelection selected;
					const bool supported = views <= 1 || row.supports_multiview;
					CHECK(Renderer::_select_native_pass(row.mode, views, defer_fog, 73, 3, selected) == supported);
					if (!supported) {
						continue;
					}
					CHECK(selected.pass_mode == row.mode);
					const auto expected = views > 1 ? row.multiview : row.mono;
					CHECK(selected.version == expected);
					CHECK(selected.lightmap_version == expected);
					CHECK(selected.version_for_surface(false) == expected);
					CHECK(selected.version_for_surface(true) == expected);
					CHECK(selected.framebuffer_format == 73);
					CHECK(selected.subpass == 3);
				}
			}
		}
	}

	static void color_versions() {
		using Renderer = RenderForwardMobile;
		using Shader = SceneShaderForwardMobile;
		struct Row {
			uint32_t views;
			bool defer_fog;
			Shader::ShaderVersion version;
			Shader::ShaderVersion lightmap;
		};
		const Row rows[] = {
			{ 0, false, Shader::SHADER_VERSION_COLOR_PASS, Shader::SHADER_VERSION_LIGHTMAP_COLOR_PASS },
			{ 1, false, Shader::SHADER_VERSION_COLOR_PASS, Shader::SHADER_VERSION_LIGHTMAP_COLOR_PASS },
			{ 2, false, Shader::SHADER_VERSION_COLOR_PASS_MULTIVIEW, Shader::SHADER_VERSION_LIGHTMAP_COLOR_PASS_MULTIVIEW },
			{ 0, true, Shader::SHADER_VERSION_COLOR_FOG_MASK, Shader::SHADER_VERSION_LIGHTMAP_FOG_MASK },
			{ 1, true, Shader::SHADER_VERSION_COLOR_FOG_MASK, Shader::SHADER_VERSION_LIGHTMAP_FOG_MASK },
			{ 2, true, Shader::SHADER_VERSION_COLOR_FOG_MASK_MULTIVIEW, Shader::SHADER_VERSION_LIGHTMAP_FOG_MASK_MULTIVIEW },
		};
		for (auto mode : { Renderer::PASS_MODE_COLOR, Renderer::PASS_MODE_COLOR_TRANSPARENT }) {
			for (const Row &row : rows) {
				Renderer::NativePassSelection selected;
				REQUIRE(Renderer::_select_native_pass(mode, row.views, row.defer_fog, 101, 0, selected));
				CHECK(selected.pass_mode == mode);
				CHECK(selected.version == row.version);
				CHECK(selected.lightmap_version == row.lightmap);
				CHECK(selected.version_for_surface(false) == row.version);
				CHECK(selected.version_for_surface(true) == row.lightmap);
				CHECK(selected.framebuffer_format == 101);
				CHECK(selected.subpass == 0);
			}
		}
	}

	static void external_pipeline_warm_key_dedup() {
		using Key = RenderForwardMobile::ExternalPipelineWarmKey;
		using Hasher = RenderForwardMobile::ExternalPipelineWarmKeyHasher;
		Key a;
		a.shader_rid = RID::from_uint64(0x101);
		a.vertex_format_id = 17;
		a.fb_format = 42;
		a.subpass = 0;
		a.cull_mode = RD::POLYGON_CULL_BACK;
		a.primitive = RSE::PRIMITIVE_TRIANGLES;
		a.pass = RendererRD::ExternalPacketPass::TRANSPARENT;

		Key same = a;
		CHECK(a == same);
		CHECK(Hasher::hash(a) == Hasher::hash(same));

		HashSet<Key, Hasher> cache;
		cache.insert(a);
		CHECK(cache.has(same));

		Key diff_shader = a;
		diff_shader.shader_rid = RID::from_uint64(0x102);
		CHECK_FALSE(cache.has(diff_shader));

		Key diff_vf = a;
		diff_vf.vertex_format_id = 18;
		CHECK_FALSE(cache.has(diff_vf));

		Key diff_fb = a;
		diff_fb.fb_format = 43;
		CHECK_FALSE(cache.has(diff_fb));

		Key diff_subpass = a;
		diff_subpass.subpass = 1;
		CHECK_FALSE(cache.has(diff_subpass));

		Key diff_cull = a;
		diff_cull.cull_mode = RD::POLYGON_CULL_FRONT;
		CHECK_FALSE(cache.has(diff_cull));

		Key diff_prim = a;
		diff_prim.primitive = RSE::PRIMITIVE_TRIANGLE_STRIP;
		CHECK_FALSE(cache.has(diff_prim));

		Key diff_pass = a;
		diff_pass.pass = RendererRD::ExternalPacketPass::OPAQUE;
		CHECK_FALSE(cache.has(diff_pass));
	}

	static void native_subpass_inputs() {
		using Renderer = RenderForwardMobile;
		using Shader = SceneShaderForwardMobile;
		Renderer::NativePassSelection opaque, merged_alpha, separate_alpha, uv2;
		// Opaque fog-mask output uses pass 0. The same container's merged
		// alpha follows its existing optional fog switch and keeps regular color.
		REQUIRE(Renderer::_select_native_pass(Renderer::PASS_MODE_COLOR, 2, true, 107, 0, opaque));
		REQUIRE(Renderer::_select_native_pass(Renderer::PASS_MODE_COLOR_TRANSPARENT, 2, false, 107, 1, merged_alpha));
		CHECK(opaque.version == Shader::SHADER_VERSION_COLOR_FOG_MASK_MULTIVIEW);
		CHECK(opaque.subpass == 0);
		CHECK(merged_alpha.version == Shader::SHADER_VERSION_COLOR_PASS_MULTIVIEW);
		CHECK(merged_alpha.subpass == 1);
		// Separate alpha receives the original pre-begin getter's value; the
		// selection must neither normalize it to 0 nor borrow the opaque FB.
		REQUIRE(Renderer::_select_native_pass(Renderer::PASS_MODE_COLOR, 2, false, 109, 5, separate_alpha));
		CHECK(separate_alpha.framebuffer_format == 109);
		CHECK(separate_alpha.subpass == 5);
		CHECK(separate_alpha.version == Shader::SHADER_VERSION_COLOR_PASS_MULTIVIEW);
		REQUIRE(Renderer::_select_native_pass(Renderer::PASS_MODE_DEPTH_MATERIAL, 1, false, 113, 0, uv2));
		CHECK(uv2.version == Shader::SHADER_VERSION_DEPTH_PASS_WITH_MATERIAL);
		CHECK(uv2.lightmap_version == Shader::SHADER_VERSION_DEPTH_PASS_WITH_MATERIAL);
		CHECK(uv2.framebuffer_format == 113);
		CHECK(uv2.subpass == 0);
	}

	static void native_surface_pipeline() {
		using Renderer = RenderForwardMobile;
		using Shader = SceneShaderForwardMobile;
		// Opaque tokens are only identities for this CPU selection test. No
		// shader method, native allocation or material use is performed here.
		uint64_t identities[5] = {};
		Renderer::GeometryInstanceForwardMobile instance;
		instance.instance_count = 4;
		instance.flags_cache = Renderer::INSTANCE_DATA_FLAG_MULTIMESH | Renderer::INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D |
				Renderer::INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR | Renderer::INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA;
		instance.use_projector = true;
		instance.use_soft_shadow = true;
		instance.omni_light_count = 3;
		instance.spot_light_count = 1;
		instance.area_light_count = 0;
		instance.reflection_probe_count = 2;
		instance.decals_count = 1;
		Renderer::GeometryInstanceSurfaceDataCache surface;
		surface.owner = &instance;
		surface.primitive = RSE::PRIMITIVE_TRIANGLES;
		surface.surface = &identities[0];
		surface.surface_shadow = &identities[1];
		surface.shader = reinterpret_cast<Shader::ShaderData *>(&identities[2]);
		surface.shader_shadow = reinterpret_cast<Shader::ShaderData *>(&identities[3]);
		surface.material = reinterpret_cast<Shader::MaterialData *>(&identities[4]);
		surface.material_uniform_set = RID::from_uint64(211);
		surface.material_uniform_set_shadow = RID::from_uint64(223);
		Renderer::GeometryInstanceSurfaceDataCache *elements[] = { &surface };
		Renderer::RenderElementInfo info{};
		Shader::ShaderSpecialization base = {};
		base.packed_0 = 0x24; // Directional soft shadow and disabled fog survive.
		base.packed_1 = 0x200011; // Directional light count and sample count survive.
		base.packed_2 = 2.5f;
		Renderer::RenderListParameters params(elements, &info, 1, false, Renderer::PASS_MODE_COLOR, RID(), base, true);
		Renderer::NativeSurfacePipelineOverride override;
		Renderer::NativeSurfacePipelineSelection selected;
		for (auto mode : { Renderer::PASS_MODE_COLOR, Renderer::PASS_MODE_COLOR_TRANSPARENT }) {
			params.pass_mode = mode;
			REQUIRE(Renderer::_select_native_pass(mode, 1, false, 307, 2, params.native_pass));
			for (bool lightmap : { false, true }) {
				info.uses_lightmap = lightmap;
				REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
				CHECK(selected.shader == surface.shader);
				CHECK(selected.mesh_surface == surface.surface);
				CHECK(selected.used_material == surface.material);
				CHECK(selected.material_uniform_set == RID::from_uint64(211));
				CHECK(selected.base_key.version == (lightmap ? Shader::SHADER_VERSION_LIGHTMAP_COLOR_PASS : Shader::SHADER_VERSION_COLOR_PASS));
				CHECK(selected.base_key.framebuffer_format_id == 307);
				CHECK(selected.base_key.render_pass == 2);
				CHECK(selected.base_key.primitive_type == RSE::PRIMITIVE_TRIANGLES);
				CHECK(selected.base_key.wireframe);
				CHECK_FALSE(selected.base_key.ubershader);
				CHECK(selected.base_key.shader_specialization.packed_0 == 0xF027);
				CHECK(selected.base_key.shader_specialization.packed_1 == 0x686011);
				CHECK(selected.base_key.shader_specialization.packed_2 == 2.5f);
			}
		}
		for (bool mirror : { false, true }) {
			instance.mirror = mirror;
			for (bool reverse : { false, true }) {
				params.reverse_cull = reverse;
				REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
				CHECK(selected.cull_variant == (mirror != reverse ? Shader::ShaderData::CULL_VARIANT_REVERSED : Shader::ShaderData::CULL_VARIANT_NORMAL));
			}
		}
		override.shader = surface.shader; // Explicit debug override is ignored by shadow.
		override.material_uniform_set = RID::from_uint64(227);
		for (auto mode : { Renderer::PASS_MODE_SHADOW, Renderer::PASS_MODE_SHADOW_DP }) {
			params.pass_mode = mode;
			REQUIRE(Renderer::_select_native_pass(mode, 1, false, 311, 0, params.native_pass));
			for (bool double_sided : { false, true }) {
				surface.flags = double_sided ? Renderer::GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS : 0;
				REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
				CHECK(selected.shader == surface.shader_shadow);
				CHECK(selected.mesh_surface == surface.surface_shadow);
				CHECK(selected.used_material == nullptr);
				CHECK(selected.material_uniform_set == RID::from_uint64(223));
				CHECK(selected.base_key.version == (mode == Renderer::PASS_MODE_SHADOW ? Shader::SHADER_VERSION_SHADOW_PASS : Shader::SHADER_VERSION_SHADOW_PASS_DP));
				CHECK(selected.cull_variant == (double_sided ? Shader::ShaderData::CULL_VARIANT_DOUBLE_SIDED : Shader::ShaderData::CULL_VARIANT_NORMAL));
				CHECK(selected.base_key.shader_specialization.packed_0 == 0xF024);
				CHECK(selected.base_key.shader_specialization.packed_1 == 0x200011);
				CHECK(selected.base_key.shader_specialization.packed_2 == 2.5f);
			}
		}
		params.pass_mode = Renderer::PASS_MODE_DEPTH_MATERIAL;
		REQUIRE(Renderer::_select_native_pass(params.pass_mode, 1, false, 313, 0, params.native_pass));
		REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK(selected.cull_variant == Shader::ShaderData::CULL_VARIANT_DOUBLE_SIDED);
		CHECK(selected.used_material == nullptr);
		CHECK(selected.material_uniform_set == RID::from_uint64(227));
		CHECK(selected.mesh_surface == surface.surface);
		override = {};
		surface.surface = nullptr;
		REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK(selected.mesh_surface == nullptr);
		CHECK(selected.used_material == surface.material); // Existing draw still marks it used before skipping.
		instance.instance_count = 0;
		CHECK_FALSE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK(selected.base_key.framebuffer_format_id == 313);
		CHECK(selected.used_material == surface.material);
	}

	static void bug246a_particle_lighting_ubershader_routing() {
		using Renderer = RenderForwardMobile;
		using Shader = SceneShaderForwardMobile;
		using LightStorage = RendererRD::LightStorage;
		using TextureStorage = RendererRD::TextureStorage;

		LightStorage *prev_ls = LightStorage::get_singleton();
		TextureStorage *prev_ts = TextureStorage::get_singleton();
		LightStorage *test_ls = memnew(LightStorage(LightStorage::NativeHoldTestTag{}));
		TextureStorage *test_ts = memnew(TextureStorage(TextureStorage::NativeHoldTestTag{}));
		struct RestoreStorageScope {
			LightStorage *prev_ls = nullptr;
			TextureStorage *prev_ts = nullptr;
			LightStorage *test_ls = nullptr;
			TextureStorage *test_ts = nullptr;
			~RestoreStorageScope() {
				memdelete(test_ts);
				memdelete(test_ls);
				LightStorage::singleton = prev_ls;
				TextureStorage::singleton = prev_ts;
			}
		} restore{ prev_ls, prev_ts, test_ls, test_ts };

		uint64_t identities[5] = {};
		Renderer::GeometryInstanceForwardMobile instance;
		instance.instance_count = 1;
		instance.transformed_aabb = AABB(Vector3(-5.0f, 0.0f, -5.0f), Vector3(10.0f, 2.0f, 10.0f));
		instance.omni_light_count = 0;
		instance.spot_light_count = 0;
		instance.area_light_count = 0;
		instance.reflection_probe_count = 0;
		instance.decals_count = 0;

		Renderer::GeometryInstanceSurfaceDataCache surface;
		surface.owner = &instance;
		surface.primitive = RSE::PRIMITIVE_TRIANGLES;
		surface.surface = &identities[0];
		surface.surface_shadow = &identities[1];
		surface.shader = reinterpret_cast<Shader::ShaderData *>(&identities[2]);
		surface.shader_shadow = reinterpret_cast<Shader::ShaderData *>(&identities[3]);
		surface.material = reinterpret_cast<Shader::MaterialData *>(&identities[4]);

		Renderer::GeometryInstanceSurfaceDataCache *elements[] = { &surface };
		Renderer::RenderElementInfo info{};
		Shader::ShaderSpecialization base = {};
		Renderer::RenderListParameters params(elements, &info, 1, false, Renderer::PASS_MODE_COLOR, RID(), base, false);
		Renderer::NativeSurfacePipelineOverride override;
		Renderer::NativeSurfacePipelineSelection selected;

		// 1. No particle lights or decals -> ordinary specialized path (ubershader == false).
		REQUIRE(Renderer::_select_native_pass(Renderer::PASS_MODE_COLOR, 1, false, 401, 0, params.native_pass));
		REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK_FALSE(selected.base_key.ubershader);
		CHECK(selected.base_key.shader_specialization.omni_lights == Shader::SHADER_COUNT_NONE);

		// 2. Intersecting particle omni lights ramp 1 -> 16 -> 64:
		//    color & transparent passes route to ubershader == true while live specialization
		//    accurately transitions SINGLE -> MULTIPLE for push constants.
		test_ls->frame_particle_omni_lights.push_back({ Vector3(0.0f, 1.0f, 0.0f), 3.0f, 0u });
		for (auto mode : { Renderer::PASS_MODE_COLOR, Renderer::PASS_MODE_COLOR_TRANSPARENT }) {
			params.pass_mode = mode;
			REQUIRE(Renderer::_select_native_pass(mode, 1, false, 401, 0, params.native_pass));
			REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
			CHECK(selected.base_key.ubershader);
			CHECK(selected.base_key.shader_specialization.omni_lights == Shader::SHADER_COUNT_SINGLE);
		}
		for (uint32_t k = 1; k < 64; ++k) {
			test_ls->frame_particle_omni_lights.push_back({ Vector3(0.0f, 1.0f, 0.0f), 3.0f, k });
		}
		params.pass_mode = Renderer::PASS_MODE_COLOR;
		REQUIRE(Renderer::_select_native_pass(Renderer::PASS_MODE_COLOR, 1, false, 401, 0, params.native_pass));
		REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK(selected.base_key.ubershader);
		CHECK(selected.base_key.shader_specialization.omni_lights == Shader::SHADER_COUNT_MULTIPLE);

		// 3. Non-color passes (shadow, depth material, motion vectors) never route to ubershader.
		for (auto mode : { Renderer::PASS_MODE_SHADOW, Renderer::PASS_MODE_SHADOW_DP, Renderer::PASS_MODE_DEPTH_MATERIAL, Renderer::PASS_MODE_MOTION_VECTORS }) {
			params.pass_mode = mode;
			REQUIRE(Renderer::_select_native_pass(mode, 1, false, 403, 0, params.native_pass));
			REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
			CHECK_FALSE(selected.base_key.ubershader);
		}

		// 4. Distant (non-intersecting) scene mesh stays on specialized path.
		params.pass_mode = Renderer::PASS_MODE_COLOR;
		REQUIRE(Renderer::_select_native_pass(Renderer::PASS_MODE_COLOR, 1, false, 401, 0, params.native_pass));
		instance.transformed_aabb = AABB(Vector3(100.0f, 0.0f, 100.0f), Vector3(2.0f, 2.0f, 2.0f));
		REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK_FALSE(selected.base_key.ubershader);
		CHECK(selected.base_key.shader_specialization.omni_lights == Shader::SHADER_COUNT_NONE);

		// 5. Particle spot lights and particle decals also route intersecting color-pass meshes to ubershader.
		instance.transformed_aabb = AABB(Vector3(-5.0f, 0.0f, -5.0f), Vector3(10.0f, 2.0f, 10.0f));
		test_ls->frame_particle_omni_lights.clear();
		test_ls->frame_particle_spot_lights.push_back({ Vector3(0.0f, 1.0f, 0.0f), 4.0f, 0u });
		REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK(selected.base_key.ubershader);
		CHECK(selected.base_key.shader_specialization.spot_lights == Shader::SHADER_COUNT_SINGLE);

		test_ls->frame_particle_spot_lights.clear();
		test_ts->frame_particle_decals.push_back({ AABB(Vector3(-1.0f, 0.0f, -1.0f), Vector3(2.0f, 2.0f, 2.0f)), 0u });
		REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK(selected.base_key.ubershader);
		CHECK(selected.base_key.shader_specialization.decals);

		// If static decals already enable decals statically with no particle lights, specialized path is preserved.
		instance.decals_count = 1;
		REQUIRE(Renderer::_select_native_surface_pipeline(params, 0, override, selected));
		CHECK_FALSE(selected.base_key.ubershader);
		CHECK(selected.base_key.shader_specialization.decals);
	}

	static void failure_preserves_output() {
		using Renderer = RenderForwardMobile;
		Renderer::NativePassSelection selected;
		REQUIRE(Renderer::_select_native_pass(Renderer::PASS_MODE_COLOR, 2, true, 127, 7, selected));
		const auto original = selected;
		auto unchanged = [&]() {
			CHECK(selected.pass_mode == original.pass_mode);
			CHECK(selected.version == original.version);
			CHECK(selected.lightmap_version == original.lightmap_version);
			CHECK(selected.framebuffer_format == original.framebuffer_format);
			CHECK(selected.subpass == original.subpass);
		};
		for (auto mode : { Renderer::PASS_MODE_SHADOW_DP, Renderer::PASS_MODE_DEPTH_MATERIAL }) {
			CHECK_FALSE(Renderer::_select_native_pass(mode, 2, false, 999, 9, selected));
			unchanged();
		}
		CHECK_FALSE(Renderer::_select_native_pass(static_cast<Renderer::PassMode>(6), 1, false, 999, 9, selected));
		unchanged();
	}

	static Error wave_g_draw_external(
			const RendererRD::ExternalSurfaceSelection &p_sel,
			const RenderDataRD *p_render_data,
			RID p_material,
			uint32_t p_profile,
			bool p_has_capacity,
			RD::FramebufferFormatID p_fb_format,
			RID p_fb,
			String &r_step,
			bool p_check_motion_shader = false) {
		using namespace RendererRD;
		auto *mob = RenderForwardMobile::get_singleton();
		auto *ps = ParticlesStorage::get_singleton();
		auto *mats = MaterialStorage::get_singleton();
		auto *rd = RD::get_singleton();
		if (!mob || !ps || !mats || !rd) {
			r_step = "mobile_singletons";
			return ERR_UNAVAILABLE;
		}
		Error err = mob->ensure_native_material_recipe_sources_ready();
		if (err != OK) {
			r_step = "mobile_ensure_recipe_sources";
			return err;
		}
		mats->_update_queued_materials();
		auto *mat_data = static_cast<SceneShaderForwardMobile::MaterialData *>(mats->material_get_data(p_material, MaterialStorage::SHADER_TYPE_3D));
		if (!mat_data || !mat_data->shader_data) {
			r_step = "mobile_material_data";
			return ERR_UNAVAILABLE;
		}
		const RID shader_var = mat_data->shader_data->get_shader_variant(SceneShaderForwardMobile::SHADER_VERSION_COLOR_PASS, false, p_profile == 2, p_profile == 1);
		if (shader_var.is_null() || !mat_data->shader_data->is_valid()) {
			r_step = "mobile_get_shader_variant";
			return ERR_UNAVAILABLE;
		}
		if (p_check_motion_shader) {
			mob->scene_shader.enable_multiview_shader_group();
			const RID mv_var = mat_data->shader_data->get_shader_variant(SceneShaderForwardMobile::SHADER_VERSION_MOTION_VECTORS_MULTIVIEW, false, p_profile == 2, p_profile == 1);
			if (mv_var.is_null() || !mat_data->shader_data->is_valid()) {
				r_step = "mobile_get_motion_shader_variant";
				return ERR_UNAVAILABLE;
			}
		}
		err = mats->material_settle_native_uploads(p_material);
		if (err != OK) {
			r_step = "mobile_settle_material_uploads";
			return err;
		}

		ExternalPacketPipelineRequest pipe_req;
		pipe_req.backend = ExternalPacketPipelineRequest::Backend::MOBILE;
		pipe_req.pass = ExternalPacketPass::OPAQUE;
		pipe_req.version = SceneShaderForwardMobile::SHADER_VERSION_COLOR_PASS;
		pipe_req.framebuffer_format = p_fb_format;
		pipe_req.view_count = 1;
		SceneShaderForwardMobile::ShaderSpecialization spec = {};
		spec.omni_lights = SceneShaderForwardMobile::shader_count_for(0);
		spec.spot_lights = SceneShaderForwardMobile::shader_count_for(0);
		spec.area_lights = SceneShaderForwardMobile::shader_count_for(0);
		spec.reflection_probes = SceneShaderForwardMobile::shader_count_for(0);
		spec.directional_lights = SceneShaderForwardMobile::shader_count_for(0);
		spec.decals = false;
		spec.disable_fog = true;
		spec.luminance_multiplier = 1.0f;
		pipe_req.specialization[0] = spec.packed_0;
		pipe_req.specialization[1] = spec.packed_1;
		memcpy(&pipe_req.specialization[2], &spec.packed_2, sizeof(pipe_req.specialization[2]));

		Error set_err = OK;
		mob->_update_render_base_uniform_set(&set_err, nullptr);
		if (set_err != OK) {
			r_step = "mobile_base_uniform_set";
			return set_err;
		}
		const RID base_set = mob->render_base_uniform_set;
		const auto &samplers = mats->samplers_rd_get_default();
		Vector<RD::Uniform> pass_uniforms;
		(void)mob->_setup_render_pass_uniform_set(RenderForwardMobile::RENDER_LIST_OPAQUE, nullptr, false, RID(), samplers, false, 0u, &set_err, &pass_uniforms);
		if (set_err != OK) {
			r_step = "mobile_pass_uniform_sources";
			return set_err;
		}
		{
			static uint64_t s_uploaded_frame[2] = { UINT64_MAX, UINT64_MAX };
			static RID s_uploaded_rid[2];
			const uint64_t cur_frame = rd->get_frames_drawn();
			Vector<uint8_t> fixed_scene, fixed_instance, fixed_impl, fixed_cluster, fixed_push;
			if (RenderSceneDataRD::build_native_material_fixed_scene_data(fixed_scene) == OK &&
					mob->build_native_material_fixed_pass_data(fixed_instance, fixed_impl, fixed_cluster, fixed_push) == OK) {
				for (const RD::Uniform &u : pass_uniforms) {
					if (u.get_id_count() == 1 && u.get_id(0).is_valid() && u.binding < 2) {
						const RID buf_rid = u.get_id(0);
						if (s_uploaded_frame[u.binding] == cur_frame && s_uploaded_rid[u.binding] == buf_rid) {
							continue;
						}
						if (u.binding == 0 && !fixed_scene.is_empty()) {
							(void)rd->buffer_update(buf_rid, 0, fixed_scene.size(), fixed_scene.ptr());
							s_uploaded_frame[0] = cur_frame;
							s_uploaded_rid[0] = buf_rid;
						} else if (u.binding == 1 && !fixed_instance.is_empty()) {
							(void)rd->buffer_update(buf_rid, 0, fixed_instance.size(), fixed_instance.ptr());
							s_uploaded_frame[1] = cur_frame;
							s_uploaded_rid[1] = buf_rid;
						}
					}
				}
			}
		}
		const RID pass_set = mob->_setup_render_pass_uniform_set(RenderForwardMobile::RENDER_LIST_OPAQUE, nullptr, false, RID(), samplers, false, 0u, &set_err, nullptr);
		if (set_err != OK) {
			r_step = "mobile_pass_uniform_set";
			return set_err;
		}

		if (p_has_capacity) {
			ExternalPacketViewLease view;
			err = ps->particles_external_view_acquire(p_sel, p_render_data, view);
			if (err != OK) {
				r_step = "mobile_pre_list_view_acquire";
				return err;
			}
			const ExternalPipelinePreparation *prep_row = nullptr;
			err = mob->external_pipeline_prepare_for_view(p_sel, view, pipe_req, prep_row, true);
			const Error vr = view.release_checked();
			if (err != OK || vr != OK) {
				r_step = "mobile_pre_list_pipeline_prepare";
				return err != OK ? err : vr;
			}
		}

		TestProductionRequest::wave_g_settle_transfer_workers(rd);

		Vector<uint8_t> push_storage;
		push_storage.resize(sizeof(RenderForwardMobile::SceneState::PushConstant));
		memset(push_storage.ptrw(), 0, push_storage.size());
		struct PushCtx {
			const uint8_t *bytes;
			uint32_t no_uber_size;
			uint32_t full_size;
		} push_ctx = {
			push_storage.ptr(),
			uint32_t(sizeof(RenderForwardMobile::SceneState::PushConstant) - sizeof(RenderForwardMobile::SceneState::PushConstantUbershader)),
			uint32_t(push_storage.size())
		};

		Vector<Color> clear_colors;
		clear_colors.push_back(Color(0, 0, 0, 1));
		RD::DrawListID draw_list = rd->draw_list_begin(p_fb, RD::DRAW_CLEAR_ALL, clear_colors, 0.0f, 0);
		if (base_set.is_valid()) {
			rd->draw_list_bind_uniform_set(draw_list, base_set, 0);
		}
		if (pass_set.is_valid()) {
			rd->draw_list_bind_uniform_set(draw_list, pass_set, 1);
		}
		err = ps->particles_external_draw(
				p_sel,
				p_render_data,
				draw_list,
				pipe_req,
				+[](void *r, const ExternalSurfaceSelection &s, const ExternalPacketViewLease &v, const ExternalPacketPipelineRequest &req, const ExternalPipelinePreparation *&o) {
					return static_cast<RenderForwardMobile *>(r)->external_pipeline_prepare_for_view(s, v, req, o);
				},
				mob,
				+[](void *ctx, const ExternalPacketBinding &binding, const void *&out_push, uint32_t &out_bytes) {
					auto &pc = *static_cast<PushCtx *>(ctx);
					out_push = pc.bytes;
					out_bytes = binding.uses_ubershader() ? pc.full_size : pc.no_uber_size;
					return OK;
				},
				&push_ctx,
				ParticlesStorage::ExternalDrawPreparation::PREPARED_ONLY);
		rd->draw_list_end();
		if (err != OK) {
			r_step = "mobile_particles_external_draw";
			return err;
		}
		r_step = "ok";
		return OK;
	}

	static Error wave_g_draw_external_multi(
			const RendererRD::ExternalSurfaceSelection *p_sels,
			uint32_t p_surface_count,
			const RenderDataRD *p_render_data,
			RID p_material,
			RD::FramebufferFormatID p_fb_format,
			RID p_fb,
			bool p_use_ubershader,
			bool p_skip_prepare,
			Error *r_prep_errors,
			Error *r_draw_errors,
			String &r_step) {
		using namespace RendererRD;
		auto *mob = RenderForwardMobile::get_singleton();
		auto *ps = ParticlesStorage::get_singleton();
		auto *mats = MaterialStorage::get_singleton();
		auto *rd = RD::get_singleton();
		if (!mob || !ps || !mats || !rd || !p_sels || p_surface_count == 0) {
			r_step = "mobile_multi_singletons";
			return ERR_UNAVAILABLE;
		}
		for (uint32_t s = 0; s < p_surface_count; ++s) {
			if (r_prep_errors) {
				r_prep_errors[s] = ERR_UNCONFIGURED;
			}
			if (r_draw_errors) {
				r_draw_errors[s] = ERR_UNCONFIGURED;
			}
		}
		Error err = mob->ensure_native_material_recipe_sources_ready();
		if (err != OK) {
			r_step = "mobile_multi_ensure_recipe_sources";
			return err;
		}
		mats->_update_queued_materials();
		auto *mat_data = static_cast<SceneShaderForwardMobile::MaterialData *>(mats->material_get_data(p_material, MaterialStorage::SHADER_TYPE_3D));
		if (!mat_data || !mat_data->shader_data) {
			r_step = "mobile_multi_material_data";
			return ERR_UNAVAILABLE;
		}
		const RID shader_var = mat_data->shader_data->get_shader_variant(SceneShaderForwardMobile::SHADER_VERSION_COLOR_PASS, p_use_ubershader, false, true);
		if (shader_var.is_null() || !mat_data->shader_data->is_valid()) {
			r_step = "mobile_multi_get_shader_variant";
			return ERR_UNAVAILABLE;
		}
		err = mats->material_settle_native_uploads(p_material);
		if (err != OK) {
			r_step = "mobile_multi_settle_material_uploads";
			return err;
		}

		SceneShaderForwardMobile::ShaderSpecialization spec = {};
		spec.omni_lights = SceneShaderForwardMobile::shader_count_for(0);
		spec.spot_lights = SceneShaderForwardMobile::shader_count_for(0);
		spec.area_lights = SceneShaderForwardMobile::shader_count_for(0);
		spec.reflection_probes = SceneShaderForwardMobile::shader_count_for(0);
		spec.directional_lights = SceneShaderForwardMobile::shader_count_for(0);
		spec.decals = false;
		spec.disable_fog = true;
		spec.luminance_multiplier = 1.0f;

		ExternalPacketPipelineRequest pipe_req;
		pipe_req.backend = ExternalPacketPipelineRequest::Backend::MOBILE;
		pipe_req.pass = ExternalPacketPass::OPAQUE;
		pipe_req.version = SceneShaderForwardMobile::SHADER_VERSION_COLOR_PASS;
		pipe_req.framebuffer_format = p_fb_format;
		pipe_req.view_count = 1;
		if (p_use_ubershader) {
			pipe_req.color_flags = SceneShaderForwardMobile::EXTERNAL_COLOR_FLAG_UBERSHADER;
			pipe_req.specialization[0] = 0;
			pipe_req.specialization[1] = 0;
			pipe_req.specialization[2] = 0;
		} else {
			pipe_req.color_flags = 0;
			pipe_req.specialization[0] = spec.packed_0;
			pipe_req.specialization[1] = spec.packed_1;
			memcpy(&pipe_req.specialization[2], &spec.packed_2, sizeof(pipe_req.specialization[2]));
		}

		Error set_err = OK;
		mob->_update_render_base_uniform_set(&set_err, nullptr);
		if (set_err != OK) {
			r_step = "mobile_multi_base_uniform_set";
			return set_err;
		}
		const RID base_set = mob->render_base_uniform_set;
		const auto &samplers = mats->samplers_rd_get_default();
		Vector<RD::Uniform> pass_uniforms;
		(void)mob->_setup_render_pass_uniform_set(RenderForwardMobile::RENDER_LIST_OPAQUE, nullptr, false, RID(), samplers, false, 0u, &set_err, &pass_uniforms);
		if (set_err != OK) {
			r_step = "mobile_multi_pass_uniform_sources";
			return set_err;
		}
		{
			static uint64_t s_uploaded_frame[2] = { UINT64_MAX, UINT64_MAX };
			static RID s_uploaded_rid[2];
			const uint64_t cur_frame = rd->get_frames_drawn();
			Vector<uint8_t> fixed_scene, fixed_instance, fixed_impl, fixed_cluster, fixed_push;
			if (RenderSceneDataRD::build_native_material_fixed_scene_data(fixed_scene) == OK &&
					mob->build_native_material_fixed_pass_data(fixed_instance, fixed_impl, fixed_cluster, fixed_push) == OK) {
				for (const RD::Uniform &u : pass_uniforms) {
					if (u.get_id_count() == 1 && u.get_id(0).is_valid() && u.binding < 2) {
						const RID buf_rid = u.get_id(0);
						if (s_uploaded_frame[u.binding] == cur_frame && s_uploaded_rid[u.binding] == buf_rid) {
							continue;
						}
						if (u.binding == 0 && !fixed_scene.is_empty()) {
							(void)rd->buffer_update(buf_rid, 0, fixed_scene.size(), fixed_scene.ptr());
							s_uploaded_frame[0] = cur_frame;
							s_uploaded_rid[0] = buf_rid;
						} else if (u.binding == 1 && !fixed_instance.is_empty()) {
							(void)rd->buffer_update(buf_rid, 0, fixed_instance.size(), fixed_instance.ptr());
							s_uploaded_frame[1] = cur_frame;
							s_uploaded_rid[1] = buf_rid;
						}
					}
				}
			}
		}
		const RID pass_set = mob->_setup_render_pass_uniform_set(RenderForwardMobile::RENDER_LIST_OPAQUE, nullptr, false, RID(), samplers, false, 0u, &set_err, nullptr);
		if (set_err != OK) {
			r_step = "mobile_multi_pass_uniform_set";
			return set_err;
		}

		const bool trace_bug227 = OS::get_singleton() && OS::get_singleton()->get_environment("ANGE_TEST_STAGED_MOBILE_PIPELINE_PHASE") == "1";
		if (!p_skip_prepare) {
			for (uint32_t s = 0; s < p_surface_count; ++s) {
				ExternalPacketViewLease view;
				Error perr = ps->particles_external_view_acquire(p_sels[s], p_render_data, view);
				if (perr == OK) {
					const ExternalPipelinePreparation *prep_row = nullptr;
					perr = mob->external_pipeline_prepare_for_view(p_sels[s], view, pipe_req, prep_row, true);
					const Error vr = view.release_checked();
					if (perr == OK && vr != OK) {
						perr = vr;
					}
				}
				if (r_prep_errors) {
					r_prep_errors[s] = perr;
				}
				if (trace_bug227) {
					std::fprintf(stdout, "BUG227_PREP surface=%u err=%d\n", s, int(perr));
					std::fflush(stdout);
				}
			}
		} else {
			for (uint32_t s = 0; s < p_surface_count; ++s) {
				if (r_prep_errors) {
					r_prep_errors[s] = OK;
				}
			}
		}

		TestProductionRequest::wave_g_settle_transfer_workers(rd);

		RenderForwardMobile::SceneState::PushConstant push_constant{};
		const RD::PolygonCullMode external_cull_mode = mat_data->shader_data->get_cull_mode_from_cull_variant(SceneShaderForwardMobile::ShaderData::CULL_VARIANT_NORMAL);
		struct PushCtx {
			RenderForwardMobile::SceneState::PushConstant *push;
			const SceneShaderForwardMobile::ShaderSpecialization *spec;
			RD::PolygonCullMode cull_mode;
		} push_ctx = { &push_constant, &spec, external_cull_mode };

		Vector<Color> clear_colors;
		clear_colors.push_back(Color(0, 0, 0, 1));
		RD::DrawListID draw_list = rd->draw_list_begin(p_fb, RD::DRAW_CLEAR_ALL, clear_colors, 0.0f, 0);
		if (base_set.is_valid()) {
			rd->draw_list_bind_uniform_set(draw_list, base_set, 0);
		}
		if (pass_set.is_valid()) {
			rd->draw_list_bind_uniform_set(draw_list, pass_set, 1);
		}
		Error first_draw_err = OK;
		for (uint32_t s = 0; s < p_surface_count; ++s) {
			const Error derr = ps->particles_external_draw(
					p_sels[s],
					p_render_data,
					draw_list,
					pipe_req,
					+[](void *r, const ExternalSurfaceSelection &sel, const ExternalPacketViewLease &v, const ExternalPacketPipelineRequest &req, const ExternalPipelinePreparation *&o) {
						return static_cast<RenderForwardMobile *>(r)->external_pipeline_prepare_for_view(sel, v, req, o);
					},
					mob,
					+[](void *ctx, const ExternalPacketBinding &binding, const void *&out_push, uint32_t &out_bytes) {
						auto &pc = *static_cast<PushCtx *>(ctx);
						out_push = pc.push;
						if (binding.uses_ubershader()) {
							pc.push->ubershader.specialization = *pc.spec;
							pc.push->ubershader.constants = {};
							pc.push->ubershader.constants.cull_mode = pc.cull_mode;
							out_bytes = sizeof(RenderForwardMobile::SceneState::PushConstant);
						} else {
							out_bytes = sizeof(RenderForwardMobile::SceneState::PushConstant) - sizeof(RenderForwardMobile::SceneState::PushConstantUbershader);
						}
						return OK;
					},
					&push_ctx,
					ParticlesStorage::ExternalDrawPreparation::PREPARED_ONLY);
			if (r_draw_errors) {
				r_draw_errors[s] = derr;
			}
			if (trace_bug227) {
				std::fprintf(stdout, "BUG227_DRAW surface=%u err=%d skip_prepare=%u\n", s, int(derr), unsigned(p_skip_prepare));
				std::fflush(stdout);
			}
			if (first_draw_err == OK && derr != OK) {
				first_draw_err = derr;
			}
		}
		rd->draw_list_end();
		if (first_draw_err != OK) {
			r_step = "mobile_multi_particles_external_draw";
			return first_draw_err;
		}
		r_step = "ok";
		return OK;
	}

	static void external_indexed144_mirror_reverse_cull() {
		using Renderer = RenderForwardMobile;
		Renderer::GeometryInstanceForwardMobile owner;
		Renderer::GeometryInstanceSurfaceDataCache surface;
		surface.owner = &owner;
		SceneShaderForwardMobile::ShaderSpecialization base_spec = {};
		Renderer::RenderListParameters params(nullptr, nullptr, 0, false, Renderer::PASS_MODE_COLOR, RID(), base_spec);
		params.native_pass.pass_mode = Renderer::PASS_MODE_COLOR;
		params.view_count = 1;
		Renderer::NativeSurfacePipelineSelection selected;

		// BUG-84: external_particles uploads Identity (store_transform=false) and
		// ANGE's ribbon exporter already canonicalizes world-space CCW winding for
		// det(H) < 0, so INDEXED_144 must preserve params.reverse_cull regardless
		// of host owner->mirror (avoiding double-flip backface culling):
		surface.external_surface.profile = RendererRD::ExternalOutputConfig::INDEXED_144;
		for (bool mirror : { false, true }) {
			for (bool reverse_cull : { false, true }) {
				owner.mirror = mirror;
				params.reverse_cull = reverse_cull;
				const auto req = Renderer::_external_pipeline_request(params, surface, selected);
				CHECK(req.reverse_cull == reverse_cull);
			}
		}

		// INSTANCE_192 keeps params.reverse_cull unchanged regardless of owner->mirror:
		surface.external_surface.profile = RendererRD::ExternalOutputConfig::INSTANCE_192;
		for (bool mirror : { false, true }) {
			for (bool reverse_cull : { false, true }) {
				owner.mirror = mirror;
				params.reverse_cull = reverse_cull;
				const auto req = Renderer::_external_pipeline_request(params, surface, selected);
				CHECK(req.reverse_cull == reverse_cull);
			}
		}
	}

	static void half_res_alpha_surface_gates() {
		using Renderer = RenderForwardMobile;
		using ShaderData = SceneShaderForwardMobile::ShaderData;

		ShaderData shader(ShaderData::NativeValuePlanTestTag{});
		shader.blend_mode = ShaderData::BLEND_MODE_MIX;
		shader.depth_draw = ShaderData::DEPTH_DRAW_DISABLED;
		shader.stencil_enabled = false;
		shader.uses_screen_texture = false;

		Renderer::GeometryInstanceForwardMobile owner;
		owner.force_alpha = 0.5f;

		Renderer::GeometryInstanceSurfaceDataCache surf;
		surf.owner = &owner;
		surf.shader = &shader;
		surf.external_surface_index = 0u;

		CHECK(Renderer::_is_half_res_alpha_surface(&surf));

		// R4: DEPTH_DRAW_ALWAYS and stencil-enabled surfaces must reject half-res routing:
		shader.depth_draw = ShaderData::DEPTH_DRAW_ALWAYS;
		CHECK_FALSE(Renderer::_is_half_res_alpha_surface(&surf));

		shader.depth_draw = ShaderData::DEPTH_DRAW_DISABLED;
		shader.stencil_enabled = true;
		CHECK_FALSE(Renderer::_is_half_res_alpha_surface(&surf));

		shader.stencil_enabled = false;
		owner.force_alpha = 0.8f;
		CHECK_FALSE(Renderer::_is_half_res_alpha_surface(&surf));
	}

	static void particle_depth_slice_lru_4_slots() {
		CHECK(RendererSceneRenderRD::PARTICLE_DEPTH_SLICE_CACHE_SIZE == 4u);
#if defined(METAL_ENABLED) && defined(MACOS_ENABLED)
		RenderingContextDriverMetal context;
		REQUIRE(context.initialize() == OK);
		RenderingDevice rd;
		REQUIRE(rd.initialize(&context) == OK);

		RD::TextureFormat tf;
		tf.format = RD::DATA_FORMAT_D32_SFLOAT_S8_UINT;
		tf.texture_type = RD::TEXTURE_TYPE_2D;
		tf.width = 16;
		tf.height = 16;
		tf.depth = 1;
		tf.array_layers = 1;
		tf.mipmaps = 1;
		tf.samples = RD::TEXTURE_SAMPLES_1;
		tf.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;

		RID src_tex[5];
		for (int i = 0; i < 5; ++i) {
			src_tex[i] = rd.texture_create(tf, RD::TextureView());
			REQUIRE(src_tex[i].is_valid());
		}

		RendererSceneRenderRD::CachedParticleDepthSlice slots[RendererSceneRenderRD::PARTICLE_DEPTH_SLICE_CACHE_SIZE];
		uint64_t tick = 0;
		RID slices[4];
		for (int i = 0; i < 4; ++i) {
			slices[i] = RendererSceneRenderRD::_acquire_particle_depth_slice_from_cache(
					&rd, slots, RendererSceneRenderRD::PARTICLE_DEPTH_SLICE_CACHE_SIZE, tick, src_tex[i], tf);
			REQUIRE(slices[i].is_valid());
		}
		// Touch slot 0 so slot 1 becomes the LRU victim:
		const RID hit0 = RendererSceneRenderRD::_acquire_particle_depth_slice_from_cache(
				&rd, slots, RendererSceneRenderRD::PARTICLE_DEPTH_SLICE_CACHE_SIZE, tick, src_tex[0], tf);
		CHECK(hit0 == slices[0]);

		// Acquiring 5th texture evicts slot 1 (LRU), preserving slot 0:
		const RID slice4 = RendererSceneRenderRD::_acquire_particle_depth_slice_from_cache(
				&rd, slots, RendererSceneRenderRD::PARTICLE_DEPTH_SLICE_CACHE_SIZE, tick, src_tex[4], tf);
		REQUIRE(slice4.is_valid());
		CHECK(slots[0].source_texture == src_tex[0]);
		CHECK(slots[1].source_texture == src_tex[4]);
		CHECK(slots[2].source_texture == src_tex[2]);
		CHECK(slots[3].source_texture == src_tex[3]);
		CHECK_FALSE(rd.texture_is_valid(slices[1]));

		for (uint32_t i = 0; i < RendererSceneRenderRD::PARTICLE_DEPTH_SLICE_CACHE_SIZE; ++i) {
			if (slots[i].slice_texture.is_valid() && rd.texture_is_valid(slots[i].slice_texture)) {
				rd.free_rid(slots[i].slice_texture);
			}
		}
		for (int i = 0; i < 5; ++i) {
			rd.free_rid(src_tex[i]);
		}
#endif
	}
};

} // namespace RendererSceneRenderImplementation

namespace TestProductionRequest {
Error wave_g_mobile_draw_external(
		const RendererRD::ExternalSurfaceSelection &p_sel,
		const RenderDataRD *p_render_data,
		RID p_material,
		uint32_t p_profile,
		bool p_has_capacity,
		RD::FramebufferFormatID p_fb_format,
		RID p_fb,
		String &r_step,
		bool p_check_motion_shader) {
	return RendererSceneRenderImplementation::TestMobileNativePassSelection::wave_g_draw_external(
			p_sel, p_render_data, p_material, p_profile, p_has_capacity, p_fb_format, p_fb, r_step, p_check_motion_shader);
}

Error wave_g_mobile_draw_external_multi(
		const RendererRD::ExternalSurfaceSelection *p_sels,
		uint32_t p_surface_count,
		const RenderDataRD *p_render_data,
		RID p_material,
		RD::FramebufferFormatID p_fb_format,
		RID p_fb,
		bool p_use_ubershader,
		bool p_skip_prepare,
		Error *r_prep_errors,
		Error *r_draw_errors,
		String &r_step) {
	return RendererSceneRenderImplementation::TestMobileNativePassSelection::wave_g_draw_external_multi(
			p_sels, p_surface_count, p_render_data, p_material, p_fb_format, p_fb, p_use_ubershader, p_skip_prepare, r_prep_errors, r_draw_errors, r_step);
}
} // namespace TestProductionRequest

TEST_CASE("[B4][MobileNativePassSelection] native depth and motion versions preserve original view rules") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::non_color_versions();
}

TEST_CASE("[B4][MobileNativePassSelection] color and lightmap versions preserve fog and multiview combinations") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::color_versions();
}

TEST_CASE("[B4][MobileNativePassSelection] opaque merged alpha separate alpha and UV2 retain pass inputs") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::native_subpass_inputs();
}

TEST_CASE("[B4][MobileNativePassSelection] unsupported selection preserves the prior output") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::failure_preserves_output();
}

TEST_CASE("[B4][MobileNativePassSelection][MobileNativeSurfacePipeline] actual surface selector preserves material source cull and specialization") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::native_surface_pipeline();
}

TEST_CASE("[MobileNativePassSelection][BUG-246A] color-pass scene meshes intersecting dynamic GPU particle lights or decals route to ubershader") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::bug246a_particle_lighting_ubershader_routing();
}

TEST_CASE("[ExternalOutput][MobileNativePassSelection] BUG-84 INDEXED_144 preserves hardware face culling on mirrored host scale") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::external_indexed144_mirror_reverse_cull();
}

TEST_CASE("[V55-A][MobileNativePassSelection] external pipeline warm key deduplicates across all 7 dimensions") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::external_pipeline_warm_key_dedup();
}

TEST_CASE("[MobileNativePassSelection][R4] _is_half_res_alpha_surface rejects DEPTH_DRAW_ALWAYS and stencil") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::half_res_alpha_surface_gates();
}

TEST_CASE("[MobileNativePassSelection][R4] particle depth slice cache preserves 4 slots with LRU eviction") {
	RendererSceneRenderImplementation::TestMobileNativePassSelection::particle_depth_slice_lru_4_slots();
}

#if defined(MACOS_ENABLED) && defined(MODULE_PARTICLES_RUNTIME_TESTS_ENABLED)
TEST_CASE("[ExternalOutput][Mobile][BUG-227] 4-mesh INSTANCE_192 prepares and draws all 4 surfaces") {
	if (OS::get_singleton()->get_environment("GODOT_SKIP_LIVE_METAL_SUBPROCESS") == "1") {
		return;
	}
	const String exe = OS::get_singleton()->get_executable_path();
	REQUIRE(!exe.is_empty());
	const String repo_root = exe.get_base_dir().path_join("..").simplify_path();
	const String fixture_dir = repo_root.path_join("tests/servers/rendering/fixtures/external_native_output_e2e");
	REQUIRE(DirAccess::dir_exists_absolute(fixture_dir));

	OS::get_singleton()->set_environment("ANGE_MACOS_BACKGROUND_RENDER", "1");
	OS::get_singleton()->set_environment("ANGE_BUG227_ONLY", "1");

	List<String> args;
	args.push_back("--display-driver");
	args.push_back("macos");
	args.push_back("--rendering-driver");
	args.push_back("metal");
	args.push_back("--rendering-method");
	args.push_back("mobile");
	args.push_back("--render-thread");
	args.push_back("safe");
	args.push_back("--audio-driver");
	args.push_back("Dummy");
	args.push_back("--path");
	args.push_back(fixture_dir);
	args.push_back("--script");
	args.push_back("res://run.gd");

	String pipe_out;
	int exit_code = -1;
	const Error err = OS::get_singleton()->execute(exe, args, &pipe_out, &exit_code, true);
	OS::get_singleton()->unset_environment("ANGE_BUG227_ONLY");
	MESSAGE(pipe_out);
	CHECK(err == OK);
	CHECK(exit_code == 0);
	CHECK(pipe_out.contains("WAVE_G_NATIVE_OUTPUT_PASS"));
	CHECK(pipe_out.contains("frames_drawn=0"));
}
#endif
