// license:BSD-3-Clause
// copyright-holders:Ryan Holtz
//============================================================
//
//  chainentry.cpp - BGFX shader post-processing node
//
//  Represents a single entry in a list of post-processing
//  passes to be applied to a screen quad or buffer.
//
//============================================================

#include "chainmanager.h"

#include <bgfx/bgfx.h>
#include <bx/math.h>
#include <algorithm>
#include <cmath>

#include "chainentry.h"

#include "effect.h"
#include "clear.h"
#include "texture.h"
#include "target.h"
#include "entryuniform.h"
#include "texturemanager.h"
#include "vertex.h"
#include "suppressor.h"

#include "emucore.h"
#include "render.h"


bgfx_chain_entry::bgfx_chain_entry(std::string name, bgfx_effect* effect, clear_state* clear, std::vector<bgfx_suppressor*> suppressors, std::vector<bgfx_input_pair*> inputs,
	std::vector<bgfx_entry_uniform*> uniforms, target_manager& targets, std::string output, bool apply_tint)
	: m_name(name)
	, m_effect(effect)
	, m_clear(clear)
	, m_suppressors(suppressors)
	, m_inputs(inputs)
	, m_uniforms(uniforms)
	, m_targets(targets)
	, m_output(output)
	, m_apply_tint(apply_tint)
{
}

bgfx_chain_entry::~bgfx_chain_entry()
{
	for (bgfx_input_pair* input : m_inputs)
	{
		delete input;
	}
	m_inputs.clear();
	for (bgfx_entry_uniform* uniform : m_uniforms)
	{
		delete uniform;
	}
	m_uniforms.clear();
	if (m_clear)
	{
		delete m_clear;
	}
}

void bgfx_chain_entry::submit(int view, chain_manager::screen_prim &prim, texture_manager& textures, uint16_t screen_count, uint16_t screen_width, uint16_t screen_height,
	float screen_scale_x, float screen_scale_y, float screen_offset_x, float screen_offset_y, uint32_t rotation_type, bool swap_xy, int32_t screen)
{
	uint16_t view_width = screen_width;
	uint16_t view_height = screen_height;
	if (!setup_view(textures, view, screen_width, screen_height, screen, view_width, view_height))
	{
		return;
	}

	// Restore every uniform on this pass's (possibly shared/cached, see the comment on
	// reset_uniforms_to_default) effect to its JSON-declared default BEFORE applying this pass's own
	// bindings below - otherwise a uniform this pass doesn't explicitly rebind could keep whatever
	// value a different pass/chain last left on the shared effect instance.
	m_effect->reset_uniforms_to_default();

	for (bgfx_input_pair* input : m_inputs)
	{
		input->bind(m_effect, screen);
	}

	uint32_t tint = 0xffffffff;
	if (m_apply_tint)
	{
		const uint8_t a = (uint8_t)std::round(prim.m_prim->color.a * 255);
		const uint8_t r = (uint8_t)std::round(prim.m_prim->color.r * 255);
		const uint8_t g = (uint8_t)std::round(prim.m_prim->color.g * 255);
		const uint8_t b = (uint8_t)std::round(prim.m_prim->color.b * 255);
		tint = (a << 24) | (b << 16) | (g << 8) | r;
	}

	bgfx::TransientVertexBuffer buffer;
	if (!put_screen_buffer(view_width, view_height, tint, &buffer))
	{
		// Transient buffers are shared by every submit in the frame.  A chain pass becoming
		// active at runtime (for example Deconvergence when a convergence slider leaves zero)
		// can exhaust the remaining space.  Never pass an uninitialised handle to bgfx.
		return;
	}
	bgfx::setVertexBuffer(0, &buffer);

	setup_auto_uniforms(prim, textures, screen_count, view_width, view_height, screen_width, screen_height, screen_scale_x, screen_scale_y, screen_offset_x, screen_offset_y,
		rotation_type, swap_xy, screen);

	for (bgfx_entry_uniform* uniform : m_uniforms)
	{
		if (uniform->name() != "s_tex")
		{
			uniform->bind();
		}
	}

	// Apply any runtime uniform overrides (e.g. a per-frame CPU-computed value) on top.
	for (auto& [uname, uvals] : m_uniform_overrides)
	{
		bgfx_uniform* u = m_effect->uniform(uname);
		if (u) u->set(const_cast<float*>(uvals.data()), sizeof(float) * 4);
	}

	// Keep the full viewport, UVs and view clear. Restrict only fragment work.
	// ds0 writes glow_lo1 on the chains that skip the largest level. Its box comes straight from
	// the glow buffer, so the output size does not matter.
	const bool ds0 = m_name == "wide_glow_ds0" && (m_output == "glow_lo0" || m_output == "glow_lo1") && m_inputs[0]->texture() == "glow";
	const bool ds1 = m_name == "wide_glow_ds1" && m_output == "glow_lo1" && m_inputs[0]->texture() == "glow_lo0";
	const bool us0 = prim.m_mono_glow && m_name == "wide_glow_us0" && m_output == "glow_lo0" && m_inputs[0]->texture() == "glow_lo1";
	const bool us1 = prim.m_mono_glow && m_name == "wide_glow_us1" && m_output == "glow_lo1" && m_inputs[0]->texture() == "glow_lo2";
	auto box = prim.m_glow_bounds;
	if ((ds0 || ds1 || us0 || us1) && box.width > 0 && box.height > 0 && !bgfx::getCaps()->originBottomLeft)
	{
		// Cover the widest kernel (+/-2 texels), filtering and rounding at each step.
		auto project = [&box](int w, int h, int pad)
		{
			const double sx = double(w) / box.width;
			const double sy = double(h) / box.height;
			box = { w, h,
				std::max(0, int(std::floor((box.left - pad) * sx))),
				std::max(0, int(std::floor((box.top - pad) * sy))),
				std::min(w, int(std::ceil((box.right + pad) * sx))),
				std::min(h, int(std::ceil((box.bottom + pad) * sy))) };
		};
		if (us0 || us1)
		{
			// Propagate nonzero support through every level, including unscissored
			// passes. Round outwards at actual target sizes (odd dimensions matter).
			// Box taps need 2 source texels with filtering, Gaussian taps need 3.
			bgfx_target *levels[] = {
				m_targets.target(screen, "glow_lo0"), m_targets.target(screen, "glow_lo1"),
				m_targets.target(screen, "glow_lo2"), m_targets.target(screen, "glow_lo3") };
			for (auto *level : levels)
			{
				if (!level || !level->width() || !level->height())
				{
					box = {};
					break;
				}
				project(level->width(), level->height(), 2);
			}
			if (box.width && box.height)
			{
				project(levels[2]->width(), levels[2]->height(), 3);
				if (us0)
					project(levels[1]->width(), levels[1]->height(), 3);
			}
		}
		else if (ds1)
		{
			auto *lo0 = m_targets.target(screen, "glow_lo0");
			if (lo0 && lo0->width() && lo0->height())
				project(lo0->width(), lo0->height(), 4);
			else
				box = {};
		}
		if (box.width && box.height)
		{
			project(view_width, view_height, (us0 || us1) ? 3 : 4);
			if (box.left < box.right && box.top < box.bottom)
				bgfx::setScissor(box.left, box.top, box.right - box.left, box.bottom - box.top);
		}
	}

	// Scissor only Vectrex pool update and emission. Keep the view clear
	// and both ping-pong page flips even when the current beam is empty.
	const auto &pool = prim.m_phosphor_bounds;
	if (pool.width == view_width && pool.height == view_height &&
		pool.left < pool.right && pool.top < pool.bottom &&
		((m_name == "Phosphor" && m_output == "phos_pool") ||
		 (m_name == "Phosphor Apply" && m_output == "internal")) &&
		!bgfx::getCaps()->originBottomLeft)
		bgfx::setScissor(pool.left, pool.top, pool.right - pool.left, pool.bottom - pool.top);

	m_effect->submit(view);

	if (m_targets.target(screen, m_output) != nullptr)
	{
		m_targets.target(screen, m_output)->page_flip();
	}
}

void bgfx_chain_entry::setup_auto_uniforms(chain_manager::screen_prim &prim, texture_manager& textures, uint16_t screen_count, uint16_t view_width, uint16_t view_height,
	uint16_t screen_width, uint16_t screen_height, float screen_scale_x, float screen_scale_y, float screen_offset_x, float screen_offset_y,
	uint32_t rotation_type, bool swap_xy, int32_t screen)
{
	setup_viewsize_uniforms(view_width, view_height);
	setup_screensize_uniforms(textures, screen_width, screen_height, screen);
	setup_screenscale_uniforms(screen_scale_x, screen_scale_y);
	setup_screenoffset_uniforms(screen_offset_x, screen_offset_y);
	setup_screencount_uniforms(screen_count);
	setup_sourcesize_uniform(prim);
	setup_targetsize_uniform(screen);
	setup_targetscale_uniform(screen);
	setup_rotationtype_uniform(rotation_type);
	setup_swapxy_uniform(swap_xy);
	setup_quaddims_uniform(prim);
	setup_screenindex_uniform(screen);
}

void bgfx_chain_entry::setup_viewsize_uniforms(uint16_t view_width, uint16_t view_height)
{
	float width(view_width);
	float height(view_height);
	bgfx_uniform* view_dims = m_effect->uniform("u_view_dims");
	if (view_dims != nullptr)
	{
		float values[2] = { width, height };
		view_dims->set(values, sizeof(float) * 2);
	}

	bgfx_uniform* inv_view_dims = m_effect->uniform("u_inv_view_dims");
	if (inv_view_dims != nullptr)
	{
		float values[2] = { -1.0f / width, 1.0f / height };
		inv_view_dims->set(values, sizeof(float) * 2);
	}
}

void bgfx_chain_entry::setup_screensize_uniforms(texture_manager& textures, uint16_t screen_width, uint16_t screen_height, int32_t screen)
{
	float width = screen_width;
	float height = screen_height;
	if (m_inputs.size() > 0)
	{
		std::string name = m_inputs[0]->texture() + std::to_string(screen);
		bgfx_texture_handle_provider* prov = textures.provider(name);
		if (prov != nullptr)
		{
			width = float(prov->width());
			height = float(prov->height());
		}
	}

	bgfx_uniform* screen_dims = m_effect->uniform("u_screen_dims");
	if (screen_dims != nullptr)
	{
		float values[2] = { width, height };
		screen_dims->set(values, sizeof(float) * 2);
	}

	bgfx_uniform* inv_screen_dims = m_effect->uniform("u_inv_screen_dims");
	if (inv_screen_dims != nullptr)
	{
		float values[2] = { 1.0f / width, 1.0f / height };
		inv_screen_dims->set(values, sizeof(float) * 2);
	}
}

void bgfx_chain_entry::setup_screenscale_uniforms(float screen_scale_x, float screen_scale_y)
{
	bgfx_uniform* screen_scale = m_effect->uniform("u_screen_scale");
	if (screen_scale != nullptr)
	{
		float values[2] = { screen_scale_x, screen_scale_y };
		screen_scale->set(values, sizeof(float) * 2);
	}
}

bool bgfx_chain_entry::has_uniform(const std::string& uname) const
{
	return m_effect->uniform(uname) != nullptr;
}

void bgfx_chain_entry::set_uniform(const std::string& uname, const float* vals, int count)
{
	auto& arr = m_uniform_overrides[uname];
	arr.fill(0.0f);
	std::copy_n(vals, std::min(count, 4), arr.begin());
}

void bgfx_chain_entry::setup_screenoffset_uniforms(float screen_offset_x, float screen_offset_y)
{
	bgfx_uniform* screen_offset = m_effect->uniform("u_screen_offset");
	if (screen_offset != nullptr)
	{
		float values[2] = { screen_offset_x, screen_offset_y };
		screen_offset->set(values, sizeof(float) * 2);
	}
}

void bgfx_chain_entry::setup_screencount_uniforms(uint16_t screen_count)
{
	bgfx_uniform* u_screen_count = m_effect->uniform("u_screen_count");
	if (u_screen_count != nullptr)
	{
		float values[1] = { float(screen_count) };
		u_screen_count->set(values, sizeof(float));
	}
}

void bgfx_chain_entry::setup_sourcesize_uniform(chain_manager::screen_prim &prim) const
{
	bgfx_uniform* source_dims = m_effect->uniform("u_source_dims");
	if (source_dims != nullptr)
	{
		source_dims->set(&prim.m_tex_width, sizeof(float) * 2);
	}
}

void bgfx_chain_entry::setup_targetsize_uniform(int32_t screen) const
{
	bgfx_uniform* target_dims = m_effect->uniform("u_target_dims");
	if (target_dims != nullptr)
	{
		bgfx_target* output = m_targets.target(screen, m_output);
		if (output != nullptr)
		{
			float values[2] = { float(output->width()), float(output->height()) };
			target_dims->set(values, sizeof(float) * 2);
		}
	}
}

void bgfx_chain_entry::setup_targetscale_uniform(int32_t screen) const
{
	bgfx_uniform* target_scale = m_effect->uniform("u_target_scale");
	if (target_scale != nullptr)
	{
		bgfx_target* output = m_targets.target(screen, m_output);
		if (output != nullptr)
		{
			float values[2] = { float(output->scale()), float(output->scale()) };
			target_scale->set(values, sizeof(float) * 2);
		}
	}
}

void bgfx_chain_entry::setup_rotationtype_uniform(uint32_t rotation_type) const
{
	bgfx_uniform* rotation_type_uniform = m_effect->uniform("u_rotation_type");
	if (rotation_type_uniform != nullptr)
	{
		float values[1] = { float(rotation_type) };
		rotation_type_uniform->set(values, sizeof(float));
	}
}

void bgfx_chain_entry::setup_swapxy_uniform(bool swap_xy) const
{
	bgfx_uniform* swap_xy_uniform = m_effect->uniform("u_swap_xy");
	if (swap_xy_uniform != nullptr)
	{
		float values[1] = { swap_xy ? 1.0f : 0.0f };
		swap_xy_uniform->set(values, sizeof(float));
	}
}

void bgfx_chain_entry::setup_quaddims_uniform(chain_manager::screen_prim &prim) const
{
	bgfx_uniform* quad_dims_uniform = m_effect->uniform("u_quad_dims");
	if (quad_dims_uniform != nullptr)
	{
		float values[2] = { float(prim.m_content_width), float(prim.m_content_height) };
		quad_dims_uniform->set(values, sizeof(float) * 2);
	}
}

void bgfx_chain_entry::setup_screenindex_uniform(int32_t screen) const
{
	bgfx_uniform* screen_index = m_effect->uniform("u_screen_index");
	if (screen_index != nullptr)
	{
		float values[1] = { float(screen) };
		screen_index->set(values, sizeof(float));
	}
}

bool bgfx_chain_entry::setup_view(texture_manager &textures, int view, uint16_t screen_width, uint16_t screen_height, int32_t screen,
	uint16_t &out_view_width, uint16_t &out_view_height) const
{
	bgfx::FrameBufferHandle handle = BGFX_INVALID_HANDLE;
	uint16_t width = screen_width;
	uint16_t height = screen_height;
	if (m_targets.target(screen, m_output) != nullptr)
	{
		bgfx_target* output = m_targets.target(screen, m_output);
		if (output->width() == 0)
		{
			return false;
		}
		handle = output->target();
		width = output->width();
		height = output->height();
	}

	bgfx::setViewFrameBuffer(view, handle);
	bgfx::setViewRect(view, 0, 0, width, height);
	out_view_width = width;
	out_view_height = height;

	const bgfx::Caps* caps = bgfx::getCaps();

	std::string name = m_inputs[0]->texture() + std::to_string(screen);
	bgfx_texture_handle_provider* first_prov = textures.provider(name);
	if (first_prov == nullptr)
		return false;
	const float right_ratio = float(first_prov->width()) / first_prov->rowpixels();

	float projMat[16];
	bx::mtxOrtho(projMat, 0.0f, right_ratio, 1.0f, 0.0f, 0.0f, 100.0f, 0.0f, caps->homogeneousDepth);
	bgfx::setViewTransform(view, nullptr, projMat);

	m_clear->bind(view);
	return true;
}

bool bgfx_chain_entry::put_screen_buffer(uint16_t screen_width, uint16_t screen_height, uint32_t screen_tint, bgfx::TransientVertexBuffer* buffer) const
{
	if (6 == bgfx::getAvailTransientVertexBuffer(6, ScreenVertex::ms_decl))
	{
		bgfx::allocTransientVertexBuffer(buffer, 6, ScreenVertex::ms_decl);
	}
	else
	{
		return false;
	}

	auto* vertex = reinterpret_cast<ScreenVertex*>(buffer->data);

	float x[4] = { 0, 1, 0, 1 };
	float y[4] = { 0, 0, 1, 1 };
	float u[4] = { 0, 1, 0, 1 };
	float v[4] = { 0, 0, 1, 1 };

	bgfx::RendererType::Enum renderer_type = bgfx::getRendererType();
	if (renderer_type == bgfx::RendererType::OpenGL || renderer_type == bgfx::RendererType::OpenGLES)
	{
		v[0] = v[1] = 1;
		v[2] = v[3] = 0;
	}

	vertex[0].m_x = x[0];
	vertex[0].m_y = y[0];
	vertex[0].m_z = 0;
	vertex[0].m_rgba = screen_tint;
	vertex[0].m_u = u[0];
	vertex[0].m_v = v[0];

	vertex[1].m_x = x[1];
	vertex[1].m_y = y[1];
	vertex[1].m_z = 0;
	vertex[1].m_rgba = screen_tint;
	vertex[1].m_u = u[1];
	vertex[1].m_v = v[1];

	vertex[2].m_x = x[3];
	vertex[2].m_y = y[3];
	vertex[2].m_z = 0;
	vertex[2].m_rgba = screen_tint;
	vertex[2].m_u = u[3];
	vertex[2].m_v = v[3];

	vertex[3].m_x = x[3];
	vertex[3].m_y = y[3];
	vertex[3].m_z = 0;
	vertex[3].m_rgba = screen_tint;
	vertex[3].m_u = u[3];
	vertex[3].m_v = v[3];

	vertex[4].m_x = x[2];
	vertex[4].m_y = y[2];
	vertex[4].m_z = 0;
	vertex[4].m_rgba = screen_tint;
	vertex[4].m_u = u[2];
	vertex[4].m_v = v[2];

	vertex[5].m_x = x[0];
	vertex[5].m_y = y[0];
	vertex[5].m_z = 0;
	vertex[5].m_rgba = screen_tint;
	vertex[5].m_u = u[0];
	vertex[5].m_v = v[0];
	return true;
}

bool bgfx_chain_entry::skip()
{
	if (m_suppressors.size() == 0)
	{
		return false;
	}

	// Group all AND/OR'd results together and OR them together (hack for now)
	// TODO: Make this a bit more logical

	bool or_suppress = false;
	int and_count = 0;
	int and_suppressed = 0;
	for (bgfx_suppressor* suppressor : m_suppressors)
	{
		if (suppressor->combine() == bgfx_suppressor::combine_mode::COMBINE_AND)
		{
			and_count++;
			if (suppressor->suppress())
			{
				and_suppressed++;
			}
		}
		else if (suppressor->combine() == bgfx_suppressor::combine_mode::COMBINE_OR)
		{
			or_suppress |= suppressor->suppress();
		}
	}

	return (and_count != 0 && and_suppressed == and_count) || or_suppress;
}
