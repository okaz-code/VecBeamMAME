// license:BSD-3-Clause
// copyright-holders:Ryan Holtz
#ifndef MAME_RENDER_DRAWBGFX_H
#define MAME_RENDER_DRAWBGFX_H

#pragma once

#include "binpacker.h"
#include "bgfx/chain.h"
#include "bgfx/chainmanager.h"
#include "bgfx/slider.h"
#include "bgfx/vertex.h"
#include "sliderdirtynotifier.h"

#include "modules/osdwindow.h"

#include "notifier.h"

#include <bgfx/bgfx.h>

#include <array>
#include <climits>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>


class texture_manager;
class target_manager;
class shader_manager;
class effect_manager;
class bgfx_texture;
class bgfx_effect;
class bgfx_target;
class bgfx_chain;
class bgfx_view;
class osd_options;
class avi_write;

/* renderer_bgfx is the information about BGFX for the current screen */
class renderer_bgfx : public osd_renderer, public slider_dirty_notifier
{
public:
	class parent_module;

	renderer_bgfx(osd_window &window, parent_module &parent_module);
	virtual ~renderer_bgfx();

	virtual int create() override;
	virtual int draw(const int update) override;

	virtual void add_audio_to_recording(const int16_t *buffer, int samples_this_frame) override;
	virtual std::vector<ui::menu_item> get_slider_list() override;
	virtual void set_sliders_dirty() override;

#ifdef OSD_SDL
	virtual int xy_to_render_target(const int x, const int y, int *xt, int *yt) override;
#endif

	virtual void save() override { }
	virtual void record() override;
	virtual void toggle_fsfx() override { }

	uint32_t get_window_width() const { return m_new_dimensions.width(); }
	uint32_t get_window_height() const { return m_new_dimensions.height(); }

	virtual render_primitive_list *get_primitives() override;

	static char const *const WINDOW_PREFIX;

private:
	enum buffer_status
	{
		BUFFER_PRE_FLUSH,
		BUFFER_FLUSH,
		BUFFER_SCREEN,
		BUFFER_EMPTY,
		BUFFER_DONE
	};

	class parent_module_holder
	{
	public:
		parent_module_holder(parent_module &parent);
		~parent_module_holder();
		parent_module &operator()() const { return m_parent; }
	private:
		parent_module &m_parent;
	};

	void vertex(ScreenVertex* vertex, float x, float y, float z, uint32_t rgba, float u, float v);
	void fullscreen_quad(ScreenVertex *v, float width, float height);
	float overlay_shadow_azimuth_radians() const;
	bool drawing_to_avi_target() const;
	void render_avi_quad();
	void update_recording();
	bool drain_recording();
	void flush_recording();
	void release_recording();

	bool update_dimensions();
	void *native_window_handle() const;

	void setup_ortho_view();

	void allocate_buffer(render_primitive *prim, uint32_t blend, bgfx::TransientVertexBuffer *buffer);
	buffer_status buffer_primitives(bool atlas_valid, render_primitive** prim, bgfx::TransientVertexBuffer* buffer, int32_t screen, int window_index);

	void render_textured_quad(render_primitive* prim, bgfx::TransientVertexBuffer* buffer, int window_index);
	// True while the frame is assembled in the linear nits work target and encoded by the HDR
	// present pass - either from an HDR-type chain, or from ordinary SDR content that has to reach
	// an HDR swapchain intact. Everything that routes a draw away from the plain sRGB gui/screen
	// effects keys on this.
	bool hdr_composite() const { return m_vec_hdr_chain || m_hdr_sdr_composite; }
	void set_hdr_gui_scale(bgfx_effect *effect, uint32_t blend, render_primitive const *prim);
	void set_hdr_screen_scale(bgfx_effect *effect, uint32_t blend);
	void render_vectrex_overlay_quad(render_primitive* prim, uint16_t view, int window_index,
			bgfx_effect *effect = nullptr);
	bool blur_overlay_shadow(float radius_px, uint16_t scale, uint16_t w, uint16_t h, const float *projection);
	bool decimate_overlay_caster(uint16_t scale, const float *projection);
	bool prepare_vectrex_overlay_masks(int window_index);
	bool prepare_vectrex_overlay(bgfx_target *screen_hdr, float seed_peak, float paper_white, int window_index);
	void render_post_screen_quad(int view, render_primitive* prim, bgfx::TransientVertexBuffer* buffer, int32_t screen, int window_index);

	void put_packed_quad(render_primitive *prim, uint32_t hash, ScreenVertex* vertex);
	void put_packed_line(render_primitive *prim, ScreenVertex* vertex);
	void put_polygon(const float* coords, uint32_t num_coords, float r, uint32_t rgba, ScreenVertex* vertex);
	void put_line(float x0, float y0, float x1, float y1, float r, uint32_t rgba, ScreenVertex* vertex, float fth = 1.0f);

	// Solid line without AA (for FBO-based vector drawing).
	// Draws a line as a single solid quad from 6 vertices. Unlike put_packed_line it has no
	// transparent edge, so it keeps uniform intensity regardless of line width and angle.
	void put_solid_line(render_primitive *prim, ScreenVertex* vertex);

	// Unified beam-energy model for sources that do NOT supply beam_energy (DVG / AVG / Cinematronics):
	// derive it renderer-side from the per-segment timestamps, in the same convention as the Vectrex
	// driver (0..1 = normal display range, > 1 = overdrive from slow sweeps / dwelling dots). Returns a
	// value on the display-intensity scale (0..1 = normal, > 1 = overdrive). Returns the plain display
	// intensity when the model is off or timestamps are unavailable. stroke_px_per_ms (>= 0) replaces
	// the per-segment sweep speed with the whole stroke's aggregate (see m_stroke_speed).
	float generic_beam_energy(render_primitive *prim, float seg_len, bool as_point, float screen_ref, float stroke_px_per_ms = -1.0f);

	// Speed/dwell density as a pure MODULATION of a device-supplied beam current, normalised to exactly
	// 1.0 at the reference sweep speed (energy_speed_norm) or reference dwell (energy_dot_ref), so a
	// chain can dial it in without moving the calibrated level. Lines run both ways (a fast sweep
	// deposits less per pixel, a slow one more) within [1/energy_line_max, energy_line_max]; dots only
	// ever boost ([1, energy_dot_max]) because the short-dwell side is already modelled by z_rise_tau.
	// Returns 1.0 when the model is off or the primitive carries no timestamps.

	// Port of the Vectrex driver's object_boost() (vectrex_v.cpp): a smooth per-object-type lift of
	// beam_energy, driven by display intensity - a bullet/explosion/star (typically drawn at higher
	// intensity than an enemy/ship) sails past energy_obj_knee and multiplies up to energy_obj_max,
	// with an extra energy_obj_star factor for point-classified (parked-dot) primitives. Model-derived
	// energy only; a device that supplies its own beam_energy already includes any such lift itself.
	// energy_obj_lift <= 0 = off (multiplier 1, unaffected). The caller applies this to POINTS ONLY
	// (see put_analytic_line) so it does not amplify fast multiplexed line content into a visible beat.
	float energy_object_lift(float intensity01, bool as_point) const;

	// Unified CRT beam jitter: one strength/time envelope drives energy and endpoint position together.
	// Endpoint noise is position-keyed, so shared vertices and coincident dot endpoints remain joined.
	void beam_jitter(float n, float x0, float y0, float x1, float y1,
		float &energy_scale, float &ox0, float &oy0, float &ox1, float &oy1);

	void set_bgfx_state(uint32_t blend);

	static uint32_t u32Color(uint32_t r, uint32_t g, uint32_t b, uint32_t a);

	bool check_for_dirty_atlas();
	bool update_atlas();
	// Atlas churn accounting; see drawbgfx.cpp. Call once per frame.
	void report_atlas_activity();
	// Vectrex overlay input tracing; see drawbgfx.cpp. Call once per frame.
	void report_vectrex_overlay_state();
	void process_atlas_packs(std::vector<std::vector<rectangle_packer::packed_rectangle>>& packed);
	uint32_t get_texture_hash(render_primitive *prim);

	void load_config(util::xml::data_node const &parentnode);
	void save_config(util::xml::data_node &parentnode);

	parent_module_holder m_module; // keep this where it will be destructed last

	bgfx_target *m_framebuffer;
	bgfx_texture *m_texture_cache;

	osd_dim m_dimensions; // Original display_mode
	osd_dim m_new_dimensions;

	// The host-rate vector presentation timer may ask for several presentations of the same
	// emulated frame. render_target::get_primitives() rebuilds and transforms the complete vector
	// list, so retain the list produced for the first presentation and reuse it for the additional
	// ones. The render target owns the list; this is a non-owning pointer valid until its next build.
	render_primitive_list *m_vector_present_primlist = nullptr;
	int m_vector_present_prim_w = 0;
	int m_vector_present_prim_h = 0;
	float m_vector_present_prim_aspect = 0.0f;
	bool m_vector_present_prim_transform = false;
	bool m_vector_present_prim_analytic = false;
	double m_vector_perf_prim_ms = 0.0;

	struct vector_perf_bucket
	{
		double prep_total_ms = 0.0;
		double prep_max_ms = 0.0;
		double prim_total_ms = 0.0;
		double prim_max_ms = 0.0;
		double frame_total_ms = 0.0;
		double frame_max_ms = 0.0;
		double scan_total_ms = 0.0;
		double scan_max_ms = 0.0;
		double analysis_total_ms = 0.0;
		double analysis_max_ms = 0.0;
		double energy_total_ms = 0.0;
		double energy_max_ms = 0.0;
		double cap_total_ms = 0.0;
		double cap_max_ms = 0.0;
		double convergence_total_ms = 0.0;
		double convergence_max_ms = 0.0;
		double geometry_total_ms = 0.0;
		double geometry_max_ms = 0.0;
		double submit_total_ms = 0.0;
		double submit_max_ms = 0.0;
		uint32_t count = 0;
	};
	vector_perf_bucket m_vector_perf[3]; // source, repeat with chain, cached repeat

	// Per-pass GPU accounting for -bgfx_debug, from bgfx::Stats::viewStats (which bgfx only
	// fills when BGFX_DEBUG_PROFILER is set and the backend supports timer queries).
	//
	// Keyed by the label bgfx_view_profile put on the view, NOT by view id: a pass lands on a
	// different id depending on which optional passes ran ahead of it that frame.
	//
	// gpu_busy is the sum of the per-view times for one frame. That is the honest "GPU was
	// working" figure. m_vector_perf_gpu_max_ms below is the frame's whole gpuTimeBegin..End
	// SPAN, which also covers the GPU sitting idle waiting for submissions, so it reads high
	// on a CPU-fed pipeline and must not be used to decide whether the GPU is saturated.
	struct view_gpu_bucket
	{
		std::string name;
		double total_ms = 0.0;
		double max_ms = 0.0;
		uint32_t frames = 0;
	};
	std::vector<view_gpu_bucket> m_view_gpu;
	std::vector<double> m_gpu_busy_ms;      // one entry per sampled frame, for avg/p95/max
	uint32_t m_gpu_view_frames_untimed = 0; // frames where no per-view timing was available
	// Dedup key for a repeated result set. ViewStats::gpuFrameNum would be the obvious choice
	// but the Metal backend never fills it in (renderer_mtl.h: "TODO: implement (currently
	// stays 0)"), so the first view's GPU begin timestamp stands in - it moves every time the
	// timer-query ring resolves something new, on every backend.
	int64_t m_gpu_last_view_begin = -1;

	int64_t m_vector_perf_window_hpc = 0;
	double m_vector_perf_gpu_max_ms = 0.0;
	double m_vector_perf_scan_ms = 0.0;
	double m_vector_perf_analysis_ms = 0.0;
	double m_vector_perf_energy_ms = 0.0;
	double m_vector_perf_cap_ms = 0.0;
	double m_vector_perf_convergence_ms = 0.0;
	double m_vector_perf_geometry_ms = 0.0;
	double m_vector_perf_submit_ms = 0.0;
	bool m_vec_chain_ran = false;
	bool m_vec_deposited_source = false;

	std::unique_ptr<texture_manager> m_textures;
	std::unique_ptr<target_manager> m_targets;
	std::unique_ptr<shader_manager> m_shaders;
	std::unique_ptr<effect_manager> m_effects;
	std::unique_ptr<chain_manager> m_chains;

	bgfx_effect *m_gui_effect[4];
	bgfx_effect *m_screen_effect[4];
	std::vector<uint32_t> m_seen_views;

	// FBO for vector drawing in the BGFX-sample style (not routed through chain_manager).
	// m_vec_render_scale scales the analytic vector FBO base and native vector-chain targets.
	// The final BGFX swapchain, UI and artwork remain at the physical window resolution.
	float m_vec_render_scale = 1.0f;
	// m_output_scale reduces the VecBeam HDR composite before a final full-window upscale.
	// The analytic vector path uses min(render, output), avoiding accidental double scaling.
	float m_output_scale = 1.0f;
	float m_vec_effective_scale = 1.0f;
	// Whether -vector_quality allows the per-channel beam spot. Unlike the scales it has no option of
	// its own to defer to, so it is applied as a clamp on the chain slider (refresh_vec_slider_cache).
	// true with no preset named: absent -vector_quality, nothing here overrides the chain.
	bool m_vec_quality_rgb_spot = true;
	// m_vec_supersample is applied after m_vec_render_scale (both dimensions).
	uint16_t m_vec_supersample = 1;
	bgfx::FrameBufferHandle m_vec_fb = BGFX_INVALID_HANDLE;
	uint16_t m_vec_fb_w = 0;
	uint16_t m_vec_fb_h = 0;
	bool m_vectors_in_fbo = false;  // whether vector LINEs were drawn into the FBO this frame
	// Chain-driven opt-in: true while the active screen-0 chain declares "vector_engine":
	// "analytic" (see bgfx_chain::vector_engine). While false the vector FBOs are released and
	// vector LINE primitives take the stock buffer_primitives path untouched.
	bool m_vec_engine_active = false;
	// Emulated time (ms) at this present, cached once per frame for the unified Beam Jitter time axis.
	double m_vec_time_ms = 0.0;
	// Renderer energy-model aids, rebuilt by a per-frame pre-pass when active (see draw()):
	// - m_stroke_speed: per-primitive stroke-aggregate beam speed (px/ms) from cap_flags-delimited
	//   stroke runs (Vectrex RAMP strokes; sources without cap_flags never populate it), smoothing
	//   per-segment quantization noise along curves.
	// - m_dwell_scale: per-primitive energy scale (< 1) capping the additive pile-up of consecutive
	//   dots parked at one spot (the Vectrex driver model's "Dwell accum limit" equivalent).
	std::unordered_map<const render_primitive*, float> m_stroke_speed;
	std::unordered_map<const render_primitive*, float> m_dwell_scale;
	// Optional display-list arrival attenuation for untimed vector sources. Built once per frame from
	// cumulative segment length; values affect final light deposit only, never energy or beam width.

public:
	// Per-frame cache of every chain slider the per-vector hot paths read. slider_value() is a
	// string concatenation plus a linear scan over every chain slider; put_analytic_line reads
	// dozens of sliders per vector, so on a busy scene that was >100k lookups per frame. The
	// cache is refreshed once per draw() (~80 lookups), and the hot paths read plain floats.
	// Field defaults mirror the read sites' fallback values, so frames rendered before the
	// first refresh (or without a chain) behave exactly like the old chain-less reads.
	struct vec_slider_cache
	{
		float analytic_glow = 0.0f;
		float analytic_glow_width = 8.0f;
		float beam_jitter = 0.0f;  // unified energy + endpoint-position instability; 0 = off
		float beam_jitter_hz = 15.0f;
		float beam_jitter_saturation_start = 1.5f;
		float beam_jitter_saturation_range = 1.5f;
		float beam_jitter_saturation_curve = 2.0f;
		// Fraction of the jitter calibration that survives BELOW the saturation knee, as an analogue
		// noise floor. 0 = the knee gates the effect completely; 0.02 was the hardwired value.
		float beam_jitter_floor = 0.02f;
		float overload_display_compression = 1.0f;
		float beam_width_max = 1.5f;
		float beam_width_min = 1.0f;
		float beam_width_over_scale = -1.0f;
		float beam_width_overmax = 4.0f;
		float phosphor_rgb_combination_width = 0.0f; // full RGB width gain; single primaries remain unchanged
		float bezel_long_threshold = 160.0f;
		float bright_normal_cap = 1.0f;
		float bright_sigmoid = 0.0f;
		float bright_sigmoid_center = 0.5f;
		// Per-channel spot size (the exact, per-channel rasterisation path). Width multipliers plus an
		// explicit enable, so turning the cost off leaves the tuned scales intact.
		float spot_scale_red = 1.0f;
		float spot_scale_green = 1.0f;
		float spot_scale_blue = 1.0f;
		float rgb_spot_beam = 0.0f;
		float bright_threshold = 0.0f;
		float core_flat = 0.0f;
		float core_overlap_max = 0.0f; // colour chain: max-blend direct excitation to avoid overlap hotspots
		float convergence_bloom_gain = 0.0f;
		float convergence_bloom_falloff = 96.0f;
		float convergence_bloom_knee = 8.0f;
		float convergence_bloom_min_support = 110.0f;
		float convergence_bloom_source_radius = 0.0f;
		float convergence_bloom_threshold = 8.0f;
		float convergence_global_gain = 0.0f;
		float convergence_global_coverage = 0.55f;
		float deflection_damping = 0.5f;
		float deflection_dynamics = 0.0f;
		float deflection_settle = 5.0f;
		float dot_no_persist_dwell = 0.0f;
		float joint_no_persist_dwell = 0.0f;
		float edge_defocus = 0.0f;
		float edge_defocus_curve = 2.0f;
		float energy_curve = 1.0f;
		// Density modulation applied ON TOP of a device-supplied beam current (0 = current only).
		// Separate from energy_infl, which still governs the fallback model for sources that supply
		// no current at all. Dots default to on: a parked beam really does deposit more.
		float energy_dot_curve = 1.6f;
		float energy_dot_max = 3.2f;
		float energy_dot_ref = 30.0f;
		float energy_dwell_cap = 16.0f;   // 16 = no cap (chains without the slider)
		float energy_infl = 0.6f;
		float energy_line_max = 4.0f;
		float energy_model = 0.0f;
		float energy_obj_knee = 0.75f;
		float energy_obj_lift = 0.0f;     // 0 = off (chains without the slider unchanged)
		float energy_obj_max = 3.0f;
		float energy_obj_sharp = 2.0f;
		float energy_obj_star = 1.5f;
		float energy_speed_norm = 0.8f;
		// Deposit = current x dwell. A device-supplied beam_energy (starwars AVG's STAT/VCTR pair) is
		// a CURRENT; the time the beam spends over a unit of screen is a separate factor and was
		// being dropped entirely, because the renderer's speed model only runs when it derives the
		// energy itself. Measured on starwars: the explosion centre sweeps at 7.06 us per screen
		// unit against 0.99 for the crawl text, so at the same current it lays down seven times the
		// energy per unit length. That ratio is the only quantity that separates the two - their
		// accumulated brightness is within a factor of two, so no brightness curve can.
		// dwell_energy_curve 0 = off.
		float dwell_energy_norm = 0.95f;   // reference sweep speed, screen widths per ms
		float dwell_energy_curve = 0.0f;
		float dwell_energy_max = 8.0f;     // cap on the slow-beam multiplier
		float point_dwell_curve = 0.0f;   // extra energy of a long-parked dot; 0 = off
		float point_dwell_ref = 40.0f;    // us
		float energy_stroke_agg = 1.0f;
		float glow_narrow = 0.0f;
		float hv_droop = 0.0f;
		float hv_droop_dim = 1.0f;
		float hv_droop_onset = 0.0f;
		float hv_droop_ref = 10.0f;
		float intensity_overdrive = 0.0f;
		float intensity_overdrive_curve = 2.0f;
		float mask_overdrive_flare = 0.0f; // colour chain: route hot core through shadow mask
		float z_rise_tau = 0.0f;

		// Read once per frame like everything above. These were plain slider_value() lookups -
		// a string concat plus a linear scan of every chain slider, per name, per frame.
		float ambient_level = 0.0f;
		float ambient_sdr_trim = 1.0f;
		float beam_flash_light = 0.0f;
		float beam_flash_ms = 0.0f;
		float beam_peak_nits = 1000.0f;
		float beam_peak_ratio = 0.0f;
		float beam_window = 0.0f;
		float beam_window_adaptive = 1.0f;
		float beam_window_latch_ms = 0.0f;
		float beam_window_scale = 1.0f;
		float cap_no_persist = 0.0f;
		float edge_glow = 0.0f;
		float edge_glow_length = 80.0f;
		float edge_glow_persist = 120.0f;
		float edge_glow_sensitivity = 1.0f;
		float edge_glow_threshold = 0.0f;
		float edge_glow_width = 10.0f;
		float flicker_blue_depth = 1.0f;
		float flicker_buckets = 6.0f;
		float flicker_green_depth = 1.0f;
		float flicker_period_ms = 16.7f;
		float flicker_red_depth = 1.0f;
		float flicker_thresh_ms = 12.0f;
		float glow_fbo_scale = 1.0f;
		float halo_quad_extent = 3.5f;
		float hdr_beam_floor_nits = 0.0f;
		float hdr_glow_stability = 1.0f;
		float hdr_headroom_override = 0.0f;
		float hdr_peak_target_nits = 0.0f;
		float hdr_rolloff_max = 1.3f;
		float hdr_sat_protect = 0.0f;
		float hdr_shoulder_start = 0.85f;
		float join_extend = 1.0f;
		float mglow_coefficient = 0.0f;
		float mglow_coverage_full = 0.85f;
		float mglow_min_distance = 0.30f;
		float overlay_ambient_light = 0.50f;
		float overlay_color_dark_level = 0.15f;
		float overlay_color_density = 2.5f;
		float overlay_color_glow = 1.10f;
		float overlay_color_highlight_bleach = 0.0f;
		float overlay_color_highlight_curve = 0.55f;
		float overlay_color_highlight_knee = 0.15f;
		float overlay_diffusion_radius = 12.0f;
		float overlay_diffusion_shape = 0.4f;
		float overlay_shadow = 0.0f;
		float overlay_shadow_azimuth = 45.0f;
		float overlay_shadow_gap = 2.73f;
		float overlay_shadow_gap_edge = 2.14f;
		float overlay_shadow_ink = 0.05f;
		// Multiplies the shadow's strength at the rim, where the plate stands furthest off the
		// tube. The gap has its own rim scale; this is the same idea for how much light the
		// shadow takes out, because a penumbra that wide spreads a thin print thin.
		float overlay_shadow_rim_gain = 1.0f;
		float overlay_shadow_source_angle = 30.0f;
		float overlay_white_diffusion = 0.10f;
		float overlay_white_reflectance = 0.25f;
		float overlay_white_transmission = 0.65f;
		float phosphor_curve = 1.2f;
		float phosphor_energy_decay = 0.0f;
		float phosphor_half_ms = 42.0f;
		float phosphor_hold_ms = 0.0f;
		float phosphor_total_ms = 500.0f;
		float point_roundness = 0.4f;
		float ray_count = 6.0f;
		float room_ambient = 1.0f;
		float sdr_beam_level = 1.0f;
		float sdr_rolloff_ceiling = 1.0f;
		float sdr_rolloff_knee = 1.0f;
		float sdr_shadow_curve = 1.0f;
		float vertex_dwell_energy = 0.0f;
		float vertex_dwell_width = 1.0f;   // Z rise-time (us); 0 = off. Dims brief-dwell dots (see put_analytic_line).
		float line_point_threshold = 2.0f;  // = LINE_POINT_THRESHOLD
		float overdrive_core = 0.0f;
		float overdrive_sat_curve = 1.0f;
		float overload_bloom = 0.0f;
		float overload_dot_gain = 1.0f;
		float overload_glow_gain = 0.0f;
		float overload_glow_width = 40.0f;
		float overload_max = 0.0f;
		float overload_ramp = 0.0f;
		float overload_threshold = 1.0f;
		float vertex_dwell_drive_curve = 0.0f;
		float vertex_dwell_drive_onset = 0.0f;
		float vertex_dwell_ref = 0.0f;
		float vertex_dwell_overlap = 0.0f;
		float vertex_dwell_overlap_radius = 3.0f;
		float vertex_dwell_overlap_ref = 4.0f;
		// Terminus pile energy: where the list ends one stroke and starts the next on the SAME point,
		// the beam stands still there while Z is down. Several strokes meeting on one spot park it
		// several times over, and the deposit is the sum of those pauses - a dwell dot, not a line end.
		// Strength of the lift toward the parked-beam level (energy_dot_*); 0 = off.
		float vertex_dwell_pile = 0.0f;
		// Resolution at which two pauses count as the same POINT (reference px), and the most one
		// pause may contribute (us). The cap turns a sum of waiting times into a count of pauses,
		// which is what the physics says: the deposit per pause is set by the Z transition, not by
		// how long the beam then waits blanked.
		float vertex_dwell_pile_radius = 0.3f;
		float vertex_dwell_pile_cap = 0.0f;
		float vertex_dwell_pile_falloff = 2.0f;
		float overload_width_add = -1.0f;
		float overload_width_bloom_link = 1.0f;
		float overload_width_center = 0.65f;
		float overload_width_steepness = 10.0f;
		float phosphor_overdrive = 0.0f;
		float isolated_dot_min_size = 0.0f;
		float point_width_scale = 1.0f;
		float point_brightness_scale = 1.0f;
		float ray_angle = 15.0f;
		float ray_count_rand = 0.0f;    // time-varying random suppression of individual rays (0 = all present)
		float hotspot_gain = 0.0f;
		float hotspot_sigma = 4.0f;
		float ray_gain = 0.0f;
		float ray_length = 60.0f;
		float ray_length_rand = 0.0f;   // time-varying per-ray length wobble (0 = static pattern)
		float ray_var = 0.6f;
		float ray_width = 1.2f;
		float ring_fill = 0.0f;
		float ring_gain = 0.0f;
		float halation_gain = 1.0f;
		float ring_min_dwell = 0.0f;
		float ring_over_gain = 0.0f;
		float ring_radius = 24.0f;
		float ring_threshold = 0.0f;
		float ring_width = 3.0f;
		float vector_image_scale = 1.0f; // board/monitor X-Y SIZE scale, applied before phosphor-face clipping
		float vector_linearity_x = 1.0f;
		float vector_linearity_y = 1.0f;
		float width_curve = 1.0f;
		float width_knee = 0.3f;
		float width_over_curve = 1.0f;
		float width_sigmoid = 0.0f;
		float width_sigmoid_center = 0.5f;
		// overdrive_knee is a vec2 (knee, ceiling); the ceiling is pre-guarded to knee + eps in
		// the refresh so chains still carrying a plain float knee keep the hard-step behaviour.
		float overdrive_knee = 0.6f;
		float overdrive_ceil = 0.6001f;
		float overdrive_color[3] = { 1.0f, 1.0f, 1.0f };
	};

private:
	vec_slider_cache m_vs;
	// Last seen state of the chain's Advanced toggle. Flipping it changes WHICH sliders the menu
	// publishes, so the list has to be marked dirty (see draw()).
	bool m_advanced_sliders_shown = false;
	void refresh_vec_slider_cache();
	// Resolve the chain's three colour primaries and hand them to the passes that use them.
	void inject_primary_basis();
	// Upload the halo pedestal/renormalisation matching m_halo_quad_extent.
	void set_halo_quad_edge(bgfx_effect *effect);
	void rebuild_vec_slider_map();
	// name->pointer map for the cache refresh, rebuilt when the screen-0 chain changes
	std::vector<std::pair<float vec_slider_cache::*, bgfx_slider*>> m_vs_map;
	bgfx_chain *m_vs_src_chain = nullptr;
	bgfx_slider *m_vs_knee0 = nullptr;
	bgfx_slider *m_vs_knee1 = nullptr;
	bgfx_slider *m_vs_ovcol[3] = { nullptr, nullptr, nullptr };
	// Analytic glow FBO: the wide-gaussian glow is drawn here, separate from the core m_vec_fb,
	// so a chain pass can add it AFTER the shadow mask (scattered light is unmasked). Colour-only.
	// Injected to the chain as "glow0" when analytic glow is active. Sized m_vec_fb * the active
	// chain's glow_fbo_scale slider (1.0 when the chain has no such slider): glow content is smooth
	// wide gaussians evaluated analytically from interpolated line-local varyings (no gl_FragCoord),
	// so a reduced raster just samples the same function at lower density - the -lite variant chain
	// sets 0.5 to quarter the fill cost of broad analytic optical footprints.
	bgfx::FrameBufferHandle m_vec_glow_fb = BGFX_INVALID_HANDLE;
	// Explicit optical effects (halation rim/fill and starburst rays), sampled directly by
	// the final composite so Glow Tail Curve / Black Toe affect ordinary glow only.
	bgfx::FrameBufferHandle m_vec_optical_fb = BGFX_INVALID_HANDLE;
	chain_manager::glow_bounds m_vec_glow_bounds;
	chain_manager::glow_bounds m_vec_phosphor_bounds;
	uint16_t m_vec_glow_fb_w = 0;
	uint16_t m_vec_glow_fb_h = 0;
	// No-persist FBO: short-dwell junction dots are drawn here (bypassing the phosphor pool) so a
	// chain pass can add them back AFTER the pool - bright while drawn, no afterimage - without ever
	// feeding them into the narrow/wide glow cascade (which m_vec_glow_fb shares). Same size/format as
	// m_vec_glow_fb; colour-only. Exposed to the chain as "npglow".
	bgfx::FrameBufferHandle m_vec_np_fb = BGFX_INVALID_HANDLE;

	// Analytic-AA vector line effect (fs_vector_line). Draws vector LINEs into m_vec_fb.
	// The subsequent post-processing is handled by the chain (JSON).
	bgfx_effect* m_line_effect = nullptr;
	// -bgfx_vec_line_shader analytic: gaussian line integral renderer (erf closed form,
	// one 6-vertex body quad per line on AnalyticLineVertex).
	bool m_line_analytic = false;
	void put_analytic_line(render_primitive *prim, AnalyticLineVertex *vertex, AnalyticLineVertex *glow_vertex = nullptr, AnalyticLineVertex *optical_vertex = nullptr, AnalyticLineVertex *np_vertex = nullptr, AnalyticLineVertex *ray_vertex = nullptr, float round_start = 1.0f, float round_end = 1.0f, float end_gain_start = 1.0f, float end_gain_finish = 1.0f, float stroke_px_per_ms = -1.0f, float dwell_scale = 1.0f,
			// Microseconds the beam spends PARKED on this stroke's hottest terminus (vertex_dwell_pile
			// pre-pass). 0 = nothing piled there.
			float pile_dwell_us = 0.0f,
			// Gain for the SCATTERED-LIGHT outputs only (overdrive flare, analytic glow, halation ring,
			// starburst rays). Under the beam time window those routes are not windowed - they have no
			// persistence of their own - so they would show a whole pass's scatter while the body shows
			// one slice of it, which reads as far too much halation on a split pass. Passing the fraction
			// of the sweep deposited so far keeps scatter in step with the light it is scattering.
			// NOT applied to the no-persist dot: there the body vertex is degenerate and the dot lives
			// entirely in that buffer, so it is beam rather than scatter and belongs at full strength.
			float aux_scale = 1.0f,
			// Per-channel attenuation of the BODY only, for cyclic flicker. Deliberately NOT applied
			// to prim->color: that would take the post-pool routes down with it, and those have no
			// persistence of their own, so the bloom would blink in step with the flicker. Only the
			// body, which the phosphor pool integrates, may be attenuated. nullptr = no attenuation.
			const float *body_rgb = nullptr);

	// Deflection-amplifier dynamics: the AVG X/Y deflection amps are second-order
	// systems, so the actual beam lags the commanded ramp and overshoots at direction changes (corner
	// "hooks", curved starts after a jump). When enabled, the beam position/velocity are integrated
	// continuously across the draw-ordered vector list and each segment is drawn as a short polyline
	// following the simulated trajectory. simulate_deflection fills out[] with DEFL_NOUT+1 points for
	// one segment (start S -> end E over draw time draw_secs) and advances the beam state; it returns
	// the trajectory in the same pixel space as the vertices. m_beam_valid resets each frame.
	static constexpr int DEFL_NOUT = 8;   // sub-quads per segment when deflection dynamics are on
	int simulate_deflection(float sx, float sy, float ex, float ey, double draw_secs, float *outx, float *outy);
	bool  m_beam_valid = false;
	float m_beam_px = 0.0f, m_beam_py = 0.0f;   // last actual beam position (pixels, drifted space)
	float m_beam_vx = 0.0f, m_beam_vy = 0.0f;   // last actual beam velocity (pixels / second)
	bool  m_defl_on = false;                    // deflection dynamics active this frame
	// How far past the line a HALO quad (analytic glow, overload halo, starburst ray, edge glow) is
	// expanded, in sigma. Their sigma runs to tens of pixels, so this is what the wide glow actually
	// costs in fill: on Star Wars vec_glow_mrt is 17% of the frame in play and 30% during the Death
	// Star explosion. The core stays at the compiled-in 3.5 (QUAD_EDGE_PEDESTAL in
	// fs_vector_line_analytic.sc); only the halos follow this, and the shader gets the matching
	// pedestal through u_halo_quad_edge so the profile still reaches zero exactly at the cut.
	float m_halo_quad_extent = 3.5f;
	// window_aux_ramp for this present: the fraction of the sweep deposited so far, which the
	// post-pool routes are scaled by so their scatter stays in step with the light scattering it.
	// It used to be baked into the aux vertices; now the aux geometry is built once per source pass
	// (see deposit_aux) and this arrives at the passes that sample those buffers instead. It has to
	// be applied BEFORE the wide-glow pyramid's first level, which reshapes with a power curve -
	// scaling after that is not the same thing.
	float m_vec_aux_ramp = 1.0f;
	bool m_vec_glow_changed = true; // glow FBO redrawn or recreated since the chain last consumed it
	// What the phosphor still has of light one pass old, and when the previous pass started, so the
	// aux ramp can credit the part of the tube this pass has not reached yet (see window_aux_ramp).
	float m_vec_aux_carry = 0.0f;
	double m_vec_aux_pass_prev = -1.0;
	uint32_t m_vec_aux_gen = ~uint32_t(0);
	bool  m_glow_on = false;                    // analytic glow (extra wide gaussian quad) active this frame
	bool  m_optical_separate = false;            // modern mono/Vectrex: explicit optics bypass glow shaping
	uint32_t m_vec_vpl = 18;                    // analytic verts per line this frame (incl. deflection / glow)
	// Glow buffer is packed: only components whose slider is active this frame get a 6-vertex slot, so a
	// chain using e.g. analytic_glow only emits 6 verts/line instead of the full 24 (the rest were
	// degenerate). Per-frame compacted slot offset for each component (vertex units; -1 = inactive),
	// and the resulting verts-per-line. Computed where m_glow_on is set, used by put_analytic_line and
	// the glow buffer allocation.
	int m_glow_off_glow  = -1;   // analytic glow dot / line gaussian (analytic_glow)
	int m_glow_off_ring  = -1;   // halation ring (ring_gain, point only)
	int m_glow_off_fill  = -1;   // halation inner fill (ring_fill, point only)
	int m_glow_off_flare = -1;   // overdrive white flare (intensity_overdrive)
	int m_glow_off_oglow = -1;   // overload-only bloom halo (overload_glow_gain)
	static constexpr int GLOW_RAY_SEGS = 3;   // taper sub-quads per starburst ray (bright thin base -> wide faint tip)
	bool m_caps_glow = false;    // cap_no_persist: short-dwell junction dots bypass the phosphor pool
	// m_vec_np_fb holds this pass's short-dwell dots, whether written on this present or retained from
	// the source frame's own one. Decides whether such a dot may be left out of the phosphor pool.
	bool m_vec_np_live = false;
	// Junction dots recently drawn, by screen position, so one that is standing still can be told
	// from one that belongs to a moving object (see joint_standing). Times are emulated seconds.
	struct joint_track
	{
		double first = 0.0;
		double last = 0.0;
		uint32_t generation = 0;
		bool standing = false;
	};
	std::unordered_map<uint64_t, joint_track> m_joint_tracks;
	uint32_t m_joint_generation = 0;
	double m_joint_now = 0.0;
	void joint_tracks_begin(uint32_t generation, double now);
	bool joint_standing(render_primitive const &prim);
	int m_glow_rays_n    = 0;    // number of rays packed per line (ray_count)
	int m_glow_vpl = 0;          // ordinary glow components only
	int m_optical_vpl = 0;       // halation rim/fill components only
	// Starburst rays get their OWN buffer sized by POINT count (not visible_count like glow): a ray
	// costs 6 * ray_count * GLOW_RAY_SEGS verts, drawn only for hot dwell points, but reserving that
	// per LINE too (the old scheme) starved the transient vertex buffer in busy/text-heavy scenes
	// (thousands of lines x >100 verts each) and froze the glow buffer for the whole scene.
	int m_ray_vpl = 0;           // point stride: ray segments plus an optional six-vertex hotspot

	// Vector linearity calibration (integrator gain error, like the board's Linear pot): each vector
	// is drawn as (commanded vector) x gain from where the beam actually ended up, so the error
	// accumulates along a contiguous stroke and resets at a jump (non-contiguous start) or new frame.
	// m_lin_cmd_e* is the previous commanded endpoint (contiguity test); m_lin_drawn_e* the previous
	// drawn endpoint (where the next contiguous vector continues from).
	bool  m_lin_valid = false;
	float m_lin_cmd_ex = 0.0f, m_lin_cmd_ey = 0.0f;
	float m_lin_drawn_ex = 0.0f, m_lin_drawn_ey = 0.0f;

	// HDR composite (vector-hdr-display-study.md 4.1). An HDR-type chain (one declaring a
	// "screen_hdr" target) outputs linear light there. The vector screen is seeded into a linear
	// work target in absolute nits, then artwork/UI quads are drawn on top with their native MAME
	// blend modes (alpha / multiply / add) in linear light - reproducing the half-mirror combine -
	// and a final pass PQ-encodes the result (gamma on an SDR swapchain).
	bool m_vec_hdr_chain = false;          // active chain is HDR-type (has a screen_hdr target)
	// Everything else that reaches an HDR swapchain: a running raster system, and MAME's own UI
	// before any system screen exists (the selector, and the game-info / warning boxes shown before
	// a system's CPU runs). Neither has a chain declaring screen_hdr, so the composite above never
	// engaged - yet the swapchain is HDR10 regardless of what kind of system is running (see the
	// preflight in create()). The frame went out through the plain sRGB gui/screen effects with no
	// PQ encode and no Rec.709 -> Rec.2020 step, so menu white landed on PQ code 1.0 = 10000 nits
	// (measured: 41.7x a 240-nit SDR white) and saturated colours came out of gamut. On macOS EDR
	// the extended-linear layer did put white on the reference white, but the missing sRGB ->
	// linear step still left midtones about 2.3x too bright.
	//
	// The answer is not to make this content HDR. SDR content belongs at SDR white, looking as it
	// does on an SDR display; composite it in linear nits at paper white and let the same present
	// pass encode it. See the predicate in draw().
	bool m_hdr_sdr_composite = false;      // HDR10/EDR output with no HDR chain: raster and/or UI
	bgfx_target *m_hdr_work = nullptr;     // linear work target (absolute nits): vector + artwork
	// RG11B10F for a chain composite and RGBA16F for the SDR one. The chain path is fill-bound and
	// carries sparse strokes, where 11F's 1.6% relative steps (3.1% on blue's 5-bit mantissa) do not
	// show. A raster screen is 8-bit sRGB source, and near white two adjacent codes are 0.89% apart
	// in linear light - less than one 11F blue step, so a smooth gradient would come out of the
	// composite coarser than it went in. Half float's 0.1% steps cost bandwidth the SDR path is not
	// short of, having no chain to pay for.
	bgfx::TextureFormat::Enum m_hdr_work_format = bgfx::TextureFormat::RG11B10F;
	bgfx_target *m_hdr_present_work = nullptr; // encoded composite before optional output upscale
	uint32_t m_hdr_work_view = UINT_MAX;   // per-frame view index the artwork/UI draws into
	bgfx_effect *m_hdr_gui_effect[4] = { nullptr, nullptr, nullptr, nullptr }; // per blend mode
	bgfx_effect *m_hdr_screen_effect = nullptr;   // seeds the work target from screen_hdr
	bgfx_effect *m_hdr_present_effect = nullptr;  // encodes the work target to the backbuffer
	bgfx_effect *m_hdr_upscale_effect = nullptr;  // encoded composite -> physical output blit
	float m_hdr_ui_nits_scale = 200.0f;     // UI stays at paper white
	float m_hdr_art_nits_scale = 200.0f;    // ordinary artwork follows Room Ambient
	// Last values reported by the present-path diagnostic, so it logs on change, not per frame.
	float m_logged_reference_white = -1.0f;
	float m_logged_glow_compensation = -1.0f;
	float m_logged_ambient_level = -1.0f;
	// Vectrex two-sided transparent overlay. Rear white ink and coloured resin/transmission are
	// rendered to optical masks and composed with screen_hdr.  Surface print images remain ordinary
	// bezel/artwork elements; the coloured-resin role itself is consumed by this optical path.
	bool m_vectrex_overlay_active = false;
	// Last reported reason the overlay path stood down, so the notice fires on change only.
	const char *m_vectrex_overlay_bail_reason = nullptr;
	bool m_vx_seen_active = false, m_vx_reported_active = false;
	bool m_vx_reported_ui_items = false, m_vx_reported_timer_with_ui = false;
	uint32_t m_vx_seen_role_quads = 0, m_vx_reported_role_quads = ~uint32_t(0);
	uint32_t m_vx_seen_plain_quads = 0, m_vx_reported_plain_quads = ~uint32_t(0);
	float m_vx_seen_seed_peak = 0.0f, m_vx_reported_seed_peak = -1.0f;
	float m_vx_seen_paper_white = 0.0f, m_vx_reported_paper_white = -1.0f;
	float m_vx_seen_ambient = 0.0f, m_vx_reported_ambient = -1.0f;
	// The ink masks are drawn before the screen chain so Glow Combine can cast the rear print's
	// shadow onto the tube's ambient pedestal; the composite then reuses them.
	bool m_vx_masks_ready = false;
	uint16_t m_vx_mask_width = 0;
	uint16_t m_vx_mask_height = 0;
	// Penumbra copy of the rear white ink, for the shadow it casts on the tube's ambient
	// illumination. ONE blurred level, at the radius the widest gap implies: the sharp mask is
	// already there, so Glow Combine mixes the two by how far the tube face has fallen away from the
	// plate and gets a penumbra that widens toward the rim without a second blur chain. A lerp is not
	// a convolution, but it is monotonic in softness, which is what this is for.
	bgfx_target *m_vectrex_overlay_caster = nullptr;
	bgfx_target *m_vectrex_overlay_shadow[2] = { nullptr, nullptr };
	// The shadow blur's input, decimated to the blur resolution, and the halfway step the
	// decimation needs when that resolution is more than eight times coarser than the window.
	bgfx_target *m_vectrex_overlay_caster_lo = nullptr;
	bgfx_target *m_vectrex_overlay_shadow_ds = nullptr;
	// The overlay is a still image. Blurring it every present would be two full-window passes at the
	// host present rate; this key skips the work until the artwork, the radius or the size moves.
	// Cache keys: the ink masks and the shadow blur are both artwork, redrawn only when the artwork,
	// its placement or the target size changes. See prepare_vectrex_overlay_masks().
	uint64_t m_vx_mask_key = 0;
	uint64_t m_vx_shadow_key = 0;
	// Where the tube face sits inside the window, in window UV. The masks are rasterised in window
	// space and Glow Combine works in chain space, so it needs this to look the ink up at all.
	float m_vx_screen_rect[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
	bool m_vx_screen_rect_valid = false;
	float m_vx_logged_strength = -1.0f;
	float m_vx_logged_face = -1.0f;
	bgfx_target *m_vectrex_overlay_white = nullptr;
	bgfx_target *m_vectrex_overlay_color = nullptr;
	bgfx_target *m_vectrex_overlay_blur[2] = { nullptr, nullptr };
	bgfx_effect *m_vectrex_overlay_mask_effect = nullptr;
	bgfx_effect *m_vectrex_overlay_blur_effect = nullptr;
	bgfx_effect *m_vectrex_overlay_punch_effect = nullptr;
	bgfx_effect *m_vectrex_overlay_downsample_effect = nullptr;
	bgfx_effect *m_vectrex_overlay_composite_effect = nullptr;
	// Optional HDR luminance diagnostic. A read-back texture receives hdr_work once per sampling
	// interval; the CPU applies the exact present roll-off to report requested/post-rolloff nits.

	// Broad glass/face scatter emitted only by a macro convergence-bloom component. Coordinates are
	// full-window UV; gain is linear relative to one nominal beam and coverage is sigma/half-diagonal.
	float m_conv_global_x = 0.5f;
	float m_conv_global_y = 0.5f;
	float m_conv_global_gain = 0.0f;
	float m_conv_global_coverage = 0.55f;
	float m_conv_global_color[3] = { 1.0f, 1.0f, 1.0f };

	std::map<uint32_t, rectangle_packer::packed_rectangle> m_hash_to_entry;
	std::vector<rectangle_packer::packable_rectangle> m_texinfo;
	rectangle_packer m_packer;

	uint32_t m_white[16*16];
	std::unique_ptr<bgfx_view> m_ortho_view;
	uint32_t m_max_view;

	std::unique_ptr<avi_write> m_avi_writer;
	bgfx_target *m_avi_target;
	bool m_avi_window_presented;       // this frame: the window was presented apart from m_avi_target
	bgfx::TextureHandle m_avi_texture;
	bitmap_rgb32 m_avi_bitmap;
	// bgfx::readTexture fills its destination buffer on the render thread, and only promises the
	// data is there once bgfx has reached the frame number it hands back - three frames later in
	// practice. A single buffer therefore cannot be requested and converted in the same frame, so
	// requests go into this ring and are converted when their frame comes up. Four slots covers
	// the three that can be in flight plus the one being requested.
	static constexpr int AVI_READBACK_SLOTS = 4;
	struct avi_readback
	{
		std::unique_ptr<uint8_t []> data;
		uint32_t ready_frame = 0;
	};
	avi_readback m_avi_readback[AVI_READBACK_SLOTS];
	int m_avi_readback_head;    // oldest request still in flight
	int m_avi_readback_count;   // requests in flight
	bool m_avi_autostart_done;  // -bgfx_avi_name recording has been started for this session

	bool m_atlas_seeded = false;   // the white texture has been packed at least once
	uint32_t m_atlas_repacks = 0;
	uint32_t m_atlas_pack_failures = 0;
	int64_t m_atlas_report_hpc = 0;

	std::unique_ptr<util::xml::file> m_config;
	// The stored configuration, kept verbatim under -bgfx_cfg_readonly so save_config can write it
	// back untouched. Null otherwise, including when there was no stored configuration to keep.
	std::unique_ptr<util::xml::file> m_config_stored;
	const util::notifier_subscription m_load_sub;
	const util::notifier_subscription m_save_sub;

	// Monitor glow: the vector device publishes the frame's shaped off-screen beam energy through
	// render_vector_stats; scaled by the chain's coefficient and injected into the monitor-glow
	// pass each frame. m_mglow_smoothed peak-tracks it (slow decay) to avoid vsync flicker.
	float m_mglow_smoothed = 0.0f;

	// Cyclic per-vector flicker (real AVG/DVG only): advances at a fixed real-time cadence
	// (flicker_period_ms) while the feature is active (busy scene), NOT once per present - so the
	// perceived flicker rate stays the same regardless of the actually-achieved present rate (a busy
	// scene running below full rate would otherwise cycle slower than a light one) and is comparable
	// across different machines/drivers. A paused/static busy scene still rotates through all
	// flicker_buckets over real elapsed time. See the "Cyclic per-vector flicker" comment in draw().
	uint64_t m_flicker_cycle = 0;
	int64_t m_flicker_last_hpc = 0;   // bx::getHPCounter() at the previous present (0 = not yet set)
	double m_flicker_accum_ms = 0.0;  // real ms accumulated toward the next bucket-cycle step
	// Perf: previous present's busyness/time-span stats, used INSTEAD of a dedicated pre-pass to
	// decide this present's flicker_busy/bucket (a one-present-stale count is imperceptible for a
	// chaotic cyclic effect). Updated from this frame's own primitive scan (drawbgfx.cpp, no extra
	// list traversal).
	int m_flicker_prev_count = 0;
	double m_flicker_prev_t0 = -1.0;
	double m_flicker_prev_t1 = -1.0;

	// Beam time window (beam_window slider), the physical alternative to cyclic flicker: instead of
	// dropping a rotating bucket, each present deposits only the slice of the sweep the beam actually
	// covered during one presentation interval, and the phosphor pool - which integrates those slices
	// back into a whole pass - holds the rest. Where a pass is longer than the presentation time it
	// receives, its tail is never deposited, and that is the flicker.
	//
	// The list handed to the renderer describes a pass that ALREADY COMPLETED (vg_flush runs only at
	// the next VGGO), so a window in absolute machine time can never intersect it. The window walks
	// the pass's own [sweep_t0, sweep_t1] instead, positioned by the emulated time elapsed since the
	// list was first presented - NOT by counting presents, which would quantise the time a pass
	// receives to the screen-update period. Deriving it from elapsed time also self-corrects when a
	// present is dropped, and freezes on its own while the machine is paused.
	// Strike light timing (see the u_phos2 injection): how long one phosphor-chain result stays on
	// screen, and how long a source pass stands before the next one re-strikes it. Both smoothed,
	// both in emulated ms, both measured rather than nominal so a display that falls short of the
	// requested rate, or vector_phosphor_rate skipping chain updates, still adds the same light.
	double m_vec_strike_step_ms = 0.0;
	double m_vec_strike_pass_ms = 0.0;
	double m_vec_strike_pass_t = -1.0;      // emulated seconds at the last source deposit
	float m_vec_strike_logged_gain = -1.0f;
	float strike_flash_gain(float light, float span_ms, float step_ms, bool flat) const;
	double m_vec_window_base_time = -1.0;   // emulated seconds at this list's first present
	// Sweep time this pass has been deposited up to, and the emulated clock at the previous present.
	// The window marches forward from where it stopped by the time that actually elapsed, so its
	// position and its width come from ONE clock and consecutive windows tile whatever the present
	// pacing does. -1 = nothing deposited yet.
	double m_vec_window_covered = -1.0;
	double m_vec_window_prev_now = -1.0;
	// BEAMWIN accounting: sweep_t0 of the pass being reported, the emulated time its presents
	// actually accumulated, and how much sweep time that bought. span vs covered says whether a
	// short deposit was the pass running out of presentation time or something else entirely.
	double m_vec_window_pass_t0 = 0.0;
	double m_vec_window_log_elapsed = 0.0;
	double m_vec_window_log_covered = 0.0;
	// Keyed on list_generation, NOT frame_id: a pass must keep its window walk for as long as its
	// list lives, and the VGGO cadence is not the screen refresh. Star Wars refreshes its vector
	// screen every 24.381 ms but issues VGGO every 6 to 11 IRQ periods (measured median 36.53 ms in
	// attract), so one list is presented across several screen updates - the stale ones. Keying on
	// frame_id gave a 34 ms sweep only 24 ms worth of window and permanently clipped its tail.
	uint32_t m_vec_window_generation = ~uint32_t(0);
	bool m_vec_window_mode = false;        // beam_window active this present (read by the later chain gate)
	// -vector_beam_idle_ms: how long the CPU has left the beam parked. clear_list() runs only at a
	// list boundary (avgdvg go_w / the Tempest jump to zero), so a halted vector generator leaves
	// MAME's retained display list valid and the renderer keeps rebuilding the whole pass's
	// scattered light from it. These track the parked interval so draw() can stop depositing once
	// the phosphor has gone dark; see the beam_idle comment there.
	// Lower bound for -vector_beam_idle_ms auto; see the beam_idle comment in draw().
	static constexpr double BEAM_IDLE_AUTO_FLOOR_MS = 250.0;
	uint32_t m_vec_idle_generation = ~uint32_t(0);
	double m_vec_idle_since = -1.0;        // emulated seconds when the current list was first seen
	bool m_vec_idle_gate = false;          // gate state last present, for the one-line transition notice
	// Hysteresis state for the sweep-versus-window-width test in draw(): engage above 1.25x the
	// window width, disengage below 1.0x, so a title whose spans straddle the threshold does not
	// flip the phosphor between per-present and vector_phosphor_rate cadence every pass.
	bool m_vec_window_engaged = false;
	// Hysteresis alone still flips on a title whose sweep length swings across the band - mhavoc
	// alternates 2.2 ms and 22 ms and flipped 31 times in a 60-second capture. Each flip switches the
	// deposit between windowed and whole-frame, which moves the phosphor cadence and steps the bloom
	// that rides on the pool. So the candidate state must also HOLD for beam_window_latch_ms of real
	// time before it is adopted: a genuine scene change persists and still crosses within a second,
	// while frame-to-frame span noise never does.
	double m_vec_window_span_peak = 0.0;        // longest sweep seen inside the hold window
	// Shortest presentation time a recent pass received - a TRUE minimum over a bounded ring. It used
	// to be a running minimum with an age release: after eight passes without a new low it adopted
	// whatever the current pass happened to be, which can be far ABOVE the real minimum. The rate is
	// span/this, so an inflated divisor walks the window too slowly and the pass ends with part of its
	// list never deposited - a region of the picture missing for that pass. A ring releases the same
	// way (old values walk out on a scene change) without ever jumping upward.
	static constexpr int VEC_WINDOW_ELAPSED_HISTORY = 16;
	float m_vec_window_elapsed_hist[VEC_WINDOW_ELAPSED_HISTORY] = { };
	int m_vec_window_elapsed_count = 0;
	int m_vec_window_elapsed_next = 0;
	double m_vec_window_elapsed_min = 0.0;
	double m_vec_window_log_rate = 1.0;         // walk rate this pass used, for the BEAMWIN line
	double m_vec_window_peak_age_ms = 0.0;      // how long the peak has stood unbeaten
	int64_t m_vec_window_latch_hpc = 0;         // bx::getHPCounter() at the previous decision
	// Flip count, because the info-level notices deliberately go quiet after reporting each state
	// once - which is exactly what hid how often this was actually toggling. Verbose only.
	uint32_t m_vec_window_flips = 0;
	bool m_vec_flicker_notice_on = false;       // last reported cyclic-flicker state
	// The beam target as a multiple of SDR white, which is what every consumer actually wants: the
	// present shader divides chain space by the reference white, and macOS reports nothing but this
	// ratio in the first place. beam_peak_ratio is the authoritative slider; a chain that still
	// declares only beam_peak_nits is converted against the configured paper white so it behaves
	// exactly as before. Absolute nits survive as an input format and in the log.
	float point_dwell_gain(render_primitive const &prim) const;
	float dwell_energy_gain(render_primitive *prim, float seg_len, bool as_point,
			float screen_ref) const;
	bool vec_beam_nits_model(float &beam_nits, float &ceiling_nits) const;
	float vec_hdr_ceiling_ratio(float fallback) const;
	float vec_beam_peak_ratio() const;
	float ambient_output_scale() const;
	// The same target expressed in chain-space nits, against the reference white the present pass
	// will normalise by. Tracks a live reference white instead of freezing one at calibration time.
	float vec_beam_peak_nits(float reference_white) const;
	// Last reported engage decision and window width, so the info-level notice in draw() fires on a
	// real change instead of every present.
	bool m_vec_window_notice_engaged = false;
	bool m_vec_window_notice_blocked = false;   // reported "on but unavailable" already
	double m_vec_window_notice_w = -1.0;
	// Each engage decision is reported once per window width, then the notices go quiet. Index by
	// the decision: [0] inert, [1] active. m_vec_window_notice_alternating suppresses the rest.
	bool m_vec_window_notice_seen[2] = { false, false };
	bool m_vec_window_notice_alternating = false;
	// -verbose accounting: one "BEAMWIN" line per pass reporting how many presents it received and
	// how much of it was deposited. deposited < total is expected - the VGGO cadence and the present
	// rate are not commensurate, so a long pass loses its tail, which IS the flicker signal - but
	// deposited > total never is, and glow must always equal total (the glow route is not windowed;
	// if it starts tracking deposited instead, bloom will blink).
	int m_vec_window_log_presents = 0;
	int m_vec_window_log_deposited = 0;
	int m_vec_window_log_total = 0;
	int m_vec_window_log_glow = 0;
	double m_vec_window_log_span = 0.0;

	// Bezel edge glow (render_vector_stats::edge_energy): exact on-window CRT screen rectangle in
	// window pixels, taken from the full-screen VECTORBUF background quad emitted by vector.cpp.
	// Unlike a bounding box learned from lit lines, this is stable on sparse/title/ranking screens.
	float m_edge_box_min_x = 1e9f, m_edge_box_min_y = 1e9f;
	float m_edge_box_max_x = -1e9f, m_edge_box_max_y = -1e9f;
	// Temporally-smoothed edge bins (instant attack, exponential release over edge_glow_persist ms):
	// the raw per-frame bins follow the beam sweep pattern frame by frame and flicker hard; the real
	// glow is smoothed by phosphor/scatter persistence and the eye's integration. [4][EDGE_GLOW_BINS]
	// (size static_asserted against render_vector_stats in drawbgfx.cpp).
	float m_edge_smooth[4][16] = {};

	// True when a new emulated frame arrived at this present (render_vector_stats::frame_id
	// advanced since the previous present). Drives the chain's phosphor-tail freeze: re-presents
	// without emulation progress (pause, menu stills) must neither decay nor pump the pools.
	uint32_t m_vec_prev_frame_id = ~uint32_t(0);
	bool m_vec_frame_advanced = false;
	float m_vec_bezel_threshold_drawn = -1.0f;
	int m_vec_cached_vector_count = 0; // retained-list count reused by host-rate re-presents
	uint16_t m_vec_cached_content_w = 0;
	uint64_t m_vec_logged_glow_key = 0;
	uint16_t m_vec_cached_content_h = 0;
	uint32_t m_vec_playback_reset = 0; // last MVEC discontinuity serial whose temporal history was cleared
	// Exact VECTORBUF face dimensions after layout, rotation and aspect-fit transforms. Spot-size
	// controls retain their historical "pixels at a 1920-wide 4:3 face" calibration: on a height-fit
	// display the physical height is converted to its 4:3-equivalent width; on a width-fit display the
	// physical width is already that reference. This makes the scale independent of game orientation
	// without changing the established landscape 4:3 defaults.
	float m_vec_res_w = 0.0f;
	float m_vec_res_h = 0.0f;
	// --- vertex_dwell_pile: parked-microsecond accumulator -----------------------------------
	// Pauses are keyed by POINT, not by beam spot. "The beam did not move" is an exact statement,
	// and resolving it at spot size instead merges the separate vertices of any small sprite into
	// one heap: at a 4.5 px radius the space wave of Major Havoc had 394 of 636 vectors lifted,
	// at 0.5 px it has 5, and the pyroid is untouched either way.
	//
	// The grid stores the PAUSES THEMSELVES, not a per-cell sum, and the read weights each one by
	// its true distance. The earlier form wrote a flat value into every cell the radius touched and
	// read a single cell, which made "is this the same heap?" a question about CELL MEMBERSHIP
	// rather than distance: two points 0.05 px apart in different cells did not merge and two 0.59
	// px apart in one cell merged completely. A shrinking sprite crossed that boundary all at once
	// and the line width stepped - Star Wars' TIE fighters are the case that showed it. Shrinking
	// the radius only moved the step to smaller sprites; it takes an exact distance to remove it.
	//
	// Keeping positions also avoids the trap in the obvious fix. Evaluating a smooth kernel at CELL
	// CENTRES and reading back bilinearly does not reconstruct the peak: a pause landing on a cell
	// centre keeps its full value while one landing on a corner loses three quarters of it, so the
	// step would have been traded for a sub-cell ripple. Evaluated against the real position there
	// is nothing to reconstruct.
	//
	// Cost: a deposit touches ONE cell (it used to touch four) and a read walks the 3x3 around the
	// terminus. Off, it is still a single branch.
	struct pile_pause { float x, y, us; int32_t next; };
	std::vector<pile_pause> m_pile_pauses;
	// Per-primitive endpoint results, by position in the primitive list; kept only to reuse capacity.
	struct dwell_terminus { float x, y; uint32_t at; int32_t next; bool is_end; };
	std::vector<std::pair<float, float>> m_term_round;
	std::vector<std::pair<float, float>> m_term_dwell;
	std::vector<dwell_terminus> m_dwell_terms;
	std::vector<std::pair<uint64_t, int32_t>> m_dwell_cells; // cell key -> newest terminus, -1 = empty slot
	struct pile_cell { uint64_t key; uint32_t stamp; int32_t head; };
	std::vector<pile_cell> m_pile_tab;
	uint32_t m_pile_mask = 0;
	uint32_t m_pile_frame = 0;
	float m_pile_inv_cell = 0.0f;
	float m_pile_radius = 0.0f;
	float m_pile_support = 0.0f;
	float m_pile_inv_support2 = 0.0f;
	bool m_pile_on = false;
	static constexpr int PILE_PROBES = 8;
	// One cell can be walked this far. A frame that parks the whole vector list on one point would
	// otherwise be O(n^2); truncating is invisible because such a heap has long since saturated the
	// dot-energy curve (sat = x^g/(x^g+1)), so the entries past the cap cannot change the result.
	static constexpr int PILE_WALK_CAP = 64;
	static uint64_t pile_key(int cx, int cy)
	{
		return (uint64_t(uint32_t(cx)) << 32) | uint64_t(uint32_t(cy));
	}
	static uint32_t pile_hash(uint64_t k)
	{
		k *= 0x9e3779b97f4a7c15ull; k ^= k >> 29; k *= 0xbf58476d1ce4e5b9ull; k ^= k >> 32;
		return uint32_t(k);
	}
	// Smooth, compact falloff: 1 at the point, 0 value AND 0 slope at the support edge. Both the
	// deposit gate (did the beam park, or was it travelling?) and the read use it, so neither can
	// contribute a step.
	float pile_weight(float d2) const
	{
		const float t = 1.0f - d2 * m_pile_inv_support2;
		return (t > 0.0f) ? (t * t) : 0.0f;
	}
	float pile_support() const { return m_pile_support; }
	void pile_grid_begin(bool enable, float radius, float falloff, int vector_count)
	{
		m_pile_on = enable;
		if (!enable)
			return;
		m_pile_radius = std::max(1.0e-3f, radius);
		// The radius keeps its meaning - the distance at which two termini are one heap - and the
		// falloff only says how far past it the weight takes to reach zero. Existing calibrations
		// (the pyroid parks at distance 0, where the weight is 1 whatever the falloff) do not move.
		m_pile_support = m_pile_radius * std::max(1.0f, falloff);
		m_pile_inv_support2 = 1.0f / (m_pile_support * m_pile_support);
		// One cell per support radius, so a read covers the whole kernel in its 3x3 neighbourhood.
		m_pile_inv_cell = 1.0f / m_pile_support;
		size_t want = 4096;
		while (want < size_t(std::max(0, vector_count)) * 4 && want < (size_t(1) << 16))
			want <<= 1;
		if (m_pile_tab.size() != want)
		{
			m_pile_tab.assign(want, pile_cell{ 0ull, 0u, -1 });
			m_pile_mask = uint32_t(want - 1);
			m_pile_frame = 0;
		}
		m_pile_pauses.clear();
		m_pile_pauses.reserve(size_t(std::max(0, vector_count)));
		// Retiring the previous frame by bumping the stamp keeps this O(1).
		m_pile_frame++;
	}
	void pile_grid_add(float x, float y, float us)
	{
		if (us <= 0.0f)
			return;
		const int32_t idx = int32_t(m_pile_pauses.size());
		const uint64_t k = pile_key(int(std::floor(x * m_pile_inv_cell)), int(std::floor(y * m_pile_inv_cell)));
		uint32_t i = pile_hash(k) & m_pile_mask;
		for (int probe = 0; probe < PILE_PROBES; probe++, i = (i + 1) & m_pile_mask)
		{
			pile_cell &c = m_pile_tab[i];
			if (c.stamp != m_pile_frame)
			{
				c.stamp = m_pile_frame; c.key = k; c.head = idx;
				m_pile_pauses.push_back(pile_pause{ x, y, us, -1 });
				return;
			}
			if (c.key == k)
			{
				m_pile_pauses.push_back(pile_pause{ x, y, us, c.head });
				c.head = idx;
				return;
			}
			// A full run of probes drops the deposit rather than growing the table mid-frame.
		}
	}
	float pile_grid_at(float x, float y) const
	{
		if (!m_pile_on)
			return 0.0f;
		const int cx0 = int(std::floor((x - m_pile_support) * m_pile_inv_cell));
		const int cx1 = int(std::floor((x + m_pile_support) * m_pile_inv_cell));
		const int cy0 = int(std::floor((y - m_pile_support) * m_pile_inv_cell));
		const int cy1 = int(std::floor((y + m_pile_support) * m_pile_inv_cell));
		float us = 0.0f;
		for (int cy = cy0; cy <= cy1; cy++)
		{
			for (int cx = cx0; cx <= cx1; cx++)
			{
				const uint64_t k = pile_key(cx, cy);
				uint32_t i = pile_hash(k) & m_pile_mask;
				for (int probe = 0; probe < PILE_PROBES; probe++, i = (i + 1) & m_pile_mask)
				{
					const pile_cell &c = m_pile_tab[i];
					if (c.stamp != m_pile_frame)
						break;
					if (c.key != k)
						continue;
					int32_t e = c.head;
					for (int walk = 0; e >= 0 && walk < PILE_WALK_CAP; walk++)
					{
						const pile_pause &p = m_pile_pauses[size_t(e)];
						const float dx = p.x - x, dy = p.y - y;
						us += p.us * pile_weight(dx * dx + dy * dy);
						e = p.next;
					}
					break;
				}
			}
		}
		return us;
	}

	float vec_res_scale()
	{
		const uint32_t si = window().index();
		const float window_w = std::max(1.0f, float(s_width[si]));
		const float window_h = std::max(1.0f, float(s_height[si]));
		const float fill_w = m_vec_res_w / window_w;
		const float fill_h = m_vec_res_h / window_h;
		const float reference_w = (fill_h + 1.0e-4f >= fill_w) ? (m_vec_res_h * (4.0f / 3.0f)) : m_vec_res_w;
		return reference_w / 1920.0f;
	}
	// Emulated time (seconds) at the previous present, used to time-calibrate the max-persist
	// (Flicker Persist) decay: hold light for ~flicker_persist ms of emulated time, refresh-
	// independent. -1 = not yet sampled. dt==0 (paused / no emulation progress) holds the image.
	double m_vec_persist_prev_t = -1.0;
	// Token budget for the expensive phosphor/monitor chain. Additional presentation-only
	// frames may consume at most vector_phosphor_rate tokens per second; emulation source
	// frames are always processed immediately and may temporarily borrow one token.
	double m_vec_phosphor_budget = 1.0;
	int64_t m_vec_phosphor_last_hpc = 0;

	// HV supply droop: excess energy from line primitives above overload_threshold loads the EHT
	// supply, so a mass-overload frame dims the whole picture and defocuses the spot, then recovers.
	// m_hv_smoothed peak-tracks the per-frame excess; m_hv_load_norm is the 0..1 onset-gated load.
	// Ordinary lines and isolated overload below hv_droop_onset have exactly no effect.
	float m_hv_smoothed = 0.0f;
	float m_hv_load_norm = 0.0f;

	static const uint16_t CACHE_SIZE;
	static const uint32_t PACKABLE_SIZE;
	static const uint32_t WHITE_HASH;

	static uint32_t s_current_view;

	// Window pixel size, per window index. MAME 0.289 retired these in favour of the per-instance
	// m_dimensions / m_new_dimensions, which the stock code now uses throughout. The vector path
	// keeps them because it reads window 0's size from code that is not window 0's renderer (the
	// chain configuration and the AVI display copy), which a per-instance member cannot express.
	// Kept in step with m_new_dimensions - assigned in create() and in the same per-frame poll -
	// so s_width[own index] and m_new_dimensions.width() are always the same value.
	static uint32_t s_width[16];
	static uint32_t s_height[16];
};

#endif // MAME_RENDER_DRAWBGFX_H
