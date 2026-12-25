$input v_color0, v_texcoord0

// license:BSD-3-Clause
// copyright-holders:okaz-code
// Monochrome/vector composite. Legacy CRT lens geometry affects ambient and bezel reflection only;
// vector emission and its glow follow only the deflection geometry (vector_geometry_uv), off by default.

#include "common.sh"
SAMPLER2D(s_base, 0);
SAMPLER2D(s_bloom, 1);
SAMPLER2D(s_optical, 2);
SAMPLER2D(s_bezel_source, 3);
SAMPLER2D(s_bezel_length, 4);
// Rear ink, for the shadow it casts on the tube's ambient illumination. Sharp and penumbra copies;
// both read black when the Vectrex overlay path is not running, which switches the term off.
SAMPLER2D(s_vx_ink, 5);
SAMPLER2D(s_vx_shadow, 6);

// Scales the post-pool aux buffers (analytic glow, halation, no-persist dots, rays) by the beam
// window's deposited fraction. The renderer used to bake this into their vertices, but their
// content only changes when a new source pass arrives, so it is built once per pass now and the
// per-present ramp arrives here instead. It has to be applied at the sample, ahead of any tonal
// reshape - scaling after a power curve is not the same scaling. 1 outside the window path.
uniform vec4 u_aux_ramp;
#define AUX_TEX2D(_sampler, _uv) (texture2D(_sampler, _uv) * u_aux_ramp.x)
// Bezel reflection reads the glow buffer WITHOUT u_aux_ramp - deliberately, and unlike every other
// consumer of that texture. The ramp scales whole-pass aux content down to the fraction of the sweep
// the body has deposited so far, so a halo never outshines the line it belongs to. The bezel is a
// different quantity: it is diffuse room-side light from the whole tube face, and the face is
// showing the whole pass, because the phosphor pool retains it between windowed presents. Ramping it
// made the bezel collapse at the start of every pass and recover over it - a pulse with no physical
// counterpart, and a severe one, because the ramp lands ahead of two expansive power curves
// (0.32 -> 0.16 after shape_wide_source -> 0.07 after shape_glow).
//
// s_bezel_length must be sampled the same way. long_light is min()'d against the source, so a ramped
// classification against an unramped source would clamp the long term and report ordinary long
// strokes as short.
#define BEZEL_TEX2D(_sampler, _uv) texture2D(_sampler, _uv)
uniform vec4 u_vx_skip_off_face;
uniform vec4 u_defocus;
uniform vec4 u_vec_pincushion_x_quad;
uniform vec4 u_vec_pincushion_y_quad;
uniform vec4 u_vec_keystone;
uniform vec4 u_vec_tilt;                 // degrees, clockwise on screen
// Direct-emission ceiling, the monochrome counterpart of the colour chain's
// masked_core_peak_emit. The pool holds the beam PEAK, so a terminus the beam dwelled on can
// sit several calibrated beams above a plain stroke; this decides how much of that survives to
// the screen instead of being handed straight to the HDR roll-off, where everything above the
// knee converges. Limits direct phosphor emission only, before the tube face and the glow, so
// scattered light is left alone. 0 = off, which is what this chain did before it had the knob.
uniform vec4 u_masked_core_peak_emit;
uniform vec4 u_glow_enable;
uniform vec4 u_phosphor_color;
uniform vec4 u_target_dims;
uniform vec4 u_quad_dims;
uniform vec4 u_ambient_color;
uniform vec4 u_ambient_level;
uniform vec4 u_room_ambient;
uniform vec4 u_ambient_output_scale;
uniform vec4 u_vx_screen_rect;  // xy = tube face origin in window UV, zw = its size
uniform vec4 u_vx_shadow;       // x = strength, y = centre gap (fraction of face width), z = rim scale, w = azimuth (radians)
uniform vec4 u_vx_shadow_ink;   // x = rear white transmission, y = rim gain on the strength
uniform vec4 u_hdr_glow_compensation;
uniform vec4 u_convergence_global;
uniform vec4 u_convergence_global_color;
uniform vec4 u_tube_distortion;
uniform vec4 u_tube_round_corner;
uniform vec4 u_tube_vignetting;
uniform vec4 u_tube_face_scale;
uniform vec4 u_vector_image_scale;
uniform vec4 u_bezel_glow_strength;
uniform vec4 u_bezel_glow_width;
uniform vec4 u_vector_render_scale;
uniform vec4 u_vec_res_scale;
uniform vec4 u_bezel_glow_curve;
uniform vec4 u_bezel_long_reflection;
uniform vec4 u_bezel_short_reflection;
uniform vec4 u_bezel_long_threshold;
uniform vec4 u_glow_tail_curve;
uniform vec4 u_glow_black_toe;
#define PINCUSHION_GAIN (5.0 / 30.0)
#define GLOW_BRIGHTNESS_GAIN 2.67

// The tube is there whenever it has a shape. It used to also need some light on it (Ambient Level, and
// in the colour chain the mask or the monitor glow), so a black tube face lost its outline and, with
// the outline, the bezel reflection - which is lit by the beam and owes nothing to the room.
float tube_active_amount()
{
	float geometry=abs(u_tube_distortion.x)+u_tube_round_corner.x;
	return step(0.0001,geometry+abs(1.0-u_tube_face_scale.x));
}
// Vector Image Scale is applied to beam coordinates before rasterisation, preserving overscan and spot width.
vec2 emission_uv(vec2 uv){return uv;}
vec2 tube_quad_dims(){return max(u_quad_dims.xy,vec2_splat(1.0));}
vec2 tube_view_scale(){return max(u_target_dims.xy,vec2_splat(1.0))/tube_quad_dims();}
vec2 tube_face_coord(vec2 uv,float active){float s=mix(1.0,clamp(u_tube_face_scale.x,0.75,1.0),active);return (uv-vec2_splat(0.5))*tube_view_scale()/s;}
vec2 tube_aspect(){vec2 dims=tube_quad_dims();return dims/max(min(dims.x,dims.y),1.0);}
float safe_distortion_divisor(float v){return abs(v)<1e-4?(v<0.0?-1e-4:1e-4):v;}
vec2 distort_centered(vec2 p,float amount)
{
	vec2 aspect=tube_aspect(),physical=p*aspect;
	float r2=dot(physical,physical),f=1.0+r2*amount;vec2 half_extent=vec2_splat(0.5)*aspect;
	float rx2=half_extent.x*half_extent.x,ry2=half_extent.y*half_extent.y;
	float fit_x=1.0+rx2*amount,fit_y=1.0+ry2*amount;
	physical*=vec2(f/safe_distortion_divisor(fit_x),f/safe_distortion_divisor(fit_y));return physical/aspect;
}
vec2 tube_quad_coord(vec2 uv,float active)
{
	return distort_centered(tube_face_coord(uv,active),u_tube_distortion.x*active);
}
// Deflection geometry: how the yoke and its amplifiers bend the picture, independent of the glass.
// Maps a screen position to where the undistorted emission is stored. Every layer the beam lights goes
// through it - body, flare, glow, halation, bezel source - so the light stays on its line; the tube
// face, the shadow mask and the ambient light do not. Relative to the picture, not the target, which
// may be wider. All zero is the identity.
vec2 vector_geometry_uv(vec2 uv)
{
	float pin_x = u_vec_pincushion_x_quad.x;
	float pin_y = u_vec_pincushion_y_quad.x;
	float keystone = u_vec_keystone.x;
	float tilt = u_vec_tilt.x;
#if BGFX_SHADER_LANGUAGE_GLSL
	// OpenGL render targets run bottom-up, so top/bottom and clockwise are mirrored here.
	keystone = -keystone;
	tilt = -tilt;
#endif
	if (pin_x == 0.0 && pin_y == 0.0 && keystone == 0.0 && tilt == 0.0)
		return uv;
	vec2 scale = tube_view_scale();
	vec2 p = (uv - vec2_splat(0.5)) * scale * 2.0;
	if (tilt != 0.0)
	{
		vec2 aspect = tube_aspect();
		float c = cos(tilt * 0.01745329);
		float s = sin(tilt * 0.01745329);
		p *= aspect;
		p = vec2(c * p.x + s * p.y, c * p.y - s * p.x) / aspect;
	}
	p *= vec2_splat(1.0) + PINCUSHION_GAIN * vec2((pin_x * p.y + keystone) * p.y, pin_y * p.x * p.x);
	return p * 0.5 / scale + vec2_splat(0.5);
}
float round_box(vec2 p,vec2 b,float r){vec2 q=abs(p)-b+r;return min(max(q.x,q.y),0.0)+length(max(q,vec2_splat(0.0)))-r;}
// These take the distorted tube coordinate and the aspect rather than deriving them, because
// main() needs the same pair for the face, the vignette and the bezel band. Deriving it inside
// each ran distort_centered three times per pixel - and tube_aspect five - for one answer.
float tube_signed_distance_at(vec2 q,vec2 aspect,float active)
{
	if(active<0.5)return -1.0;float radius=clamp(u_tube_round_corner.x*0.25,0.0,0.45);
	return round_box(q*aspect,vec2_splat(0.5)*aspect,radius);
}
float tube_face_factor_at(float sd,float active)
{
	if(active<0.5)return 1.0;vec2 dims=tube_quad_dims();
	float aa=max(fwidth(sd),1.0/max(min(dims.x,dims.y),1.0));return 1.0-smoothstep(-aa,aa,sd);
}
float tube_vignette_at(vec2 q,vec2 aspect,float active)
{
	if(active<0.5)return 1.0;float amount=max(u_tube_vignetting.x,0.0);
	float len=length(q*aspect)*(1.41421356/length(aspect));float blur=amount*0.75+0.25,radius=1.0-amount*0.25;
	return saturate(smoothstep(radius,radius-blur,len));
}
// Display-size normalised as well as render-scale normalised - see the colour combine.
float bezel_glow_width_px(){return max(u_bezel_glow_width.x,1.0)*clamp(u_vector_render_scale.x,0.1,1.0)
	*max(u_vec_res_scale.x,0.01);}

// The bezel band was deriving its own signed distance with a comment saying it had to match
// tube_signed_distance exactly - so it was the same round_box on the same coordinate, computed
// twice. It takes that distance now.
float bezel_band_at(float sd,float active)
{
	if(active<0.5||u_bezel_glow_strength.x<=0.0)return 0.0;
	vec2 dims=tube_quad_dims();float signed_px=sd*min(dims.x,dims.y);
	float width_px=bezel_glow_width_px(),curve=max(u_bezel_glow_curve.x,0.25);
	// The exp is exactly 1.0 at and inside the face boundary, so the band's inner edge was entirely
	// the step's: 0 -> full gain in one pixel. Antialias it with the same footprint tube_face_factor
	// uses on this distance field, floored at one pixel for near-tangent edges.
	float band_aa=max(fwidth(signed_px),1.0);
	return exp(-pow(max(signed_px,0.0)/width_px,curve))*smoothstep(-band_aa,band_aa,signed_px);
}
vec3 shape_glow(vec3 c)
{
	c=max(c,vec3_splat(0.0));float peak=max(c.r,max(c.g,c.b));if(peak<=1e-7)return vec3_splat(0.0);
	float pivot=0.25,curve=max(u_glow_tail_curve.x,0.1);float shaped=peak<pivot?pivot*pow(max(peak/pivot,1e-6),curve):peak;
	float toe=max(u_glow_black_toe.x,0.0);if(toe>0.0)shaped*=smoothstep(0.0,toe,peak);return c*(shaped/peak);
}
vec2 bezel_source_min()
{
	vec2 content_scale=min(tube_quad_dims()/max(u_target_dims.xy,vec2_splat(1.0)),vec2_splat(1.0));
	return (vec2_splat(1.0)-content_scale)*0.5;
}
vec2 bezel_source_max(){return vec2_splat(1.0)-bezel_source_min();}
vec2 bezel_source_axis(vec2 source_uv)
{
	vec2 content_min=bezel_source_min(),content_max=bezel_source_max();
	float nearest=abs(source_uv.x-content_min.x);vec2 axis=vec2(0.0,1.0);
	float candidate=abs(content_max.x-source_uv.x);if(candidate<nearest){nearest=candidate;axis=vec2(1.0,-1.0);}
	candidate=abs(source_uv.y-content_min.y);if(candidate<nearest){nearest=candidate;axis=vec2(2.0,1.0);}
	candidate=abs(content_max.y-source_uv.y);if(candidate<nearest)axis=vec2(3.0,-1.0);
	return axis;
}
vec2 bezel_source_edge(vec2 source_uv,vec2 axis)
{
	vec2 content_min=bezel_source_min(),content_max=bezel_source_max();
	vec2 reach=vec2_splat(bezel_glow_width_px())/max(u_target_dims.xy,vec2_splat(1.0));
	vec2 tangent_min=min(content_min+reach,content_max),tangent_max=max(content_max-reach,content_min);
	if(axis.x<0.5)return vec2(content_min.x,clamp(source_uv.y,tangent_min.y,tangent_max.y));
	if(axis.x<1.5)return vec2(content_max.x,clamp(source_uv.y,tangent_min.y,tangent_max.y));
	if(axis.x<2.5)return vec2(clamp(source_uv.x,tangent_min.x,tangent_max.x),content_min.y);
	return vec2(clamp(source_uv.x,tangent_min.x,tangent_max.x),content_max.y);
}
vec2 bezel_source_step(vec2 axis)
{
	vec2 inward=axis.x<1.5?vec2(axis.y,0.0):vec2(0.0,axis.y);
	return inward*bezel_glow_width_px()/max(u_target_dims.xy,vec2_splat(1.0));
}
vec3 apply_bezel_length_gain(vec2 uv,vec3 light)
{
	vec3 long_light=min(max(BEZEL_TEX2D(s_bezel_length,uv).rgb,vec3_splat(0.0)),light);
	vec3 short_light=max(light-long_light,vec3_splat(0.0));
	return short_light*max(u_bezel_short_reflection.x,0.0)+long_light*max(u_bezel_long_reflection.x,0.0);
}
vec3 bezel_bloom_source(vec2 edge_uv,vec2 reach_uv)
{
	// Sample raw analytic light so bezel reflection strength and reach do not
	// inherit the visible Glow Wide field.
	vec2 best_uv=edge_uv;vec3 source=apply_bezel_length_gain(best_uv,BEZEL_TEX2D(s_bezel_source,best_uv).rgb);float best_peak=max(source.r,max(source.g,source.b));
	vec2 candidate_uv=edge_uv+reach_uv*0.125;vec3 candidate=apply_bezel_length_gain(candidate_uv,BEZEL_TEX2D(s_bezel_source,candidate_uv).rgb);float peak=max(candidate.r,max(candidate.g,candidate.b));
	if(peak>best_peak){best_uv=candidate_uv;source=candidate;best_peak=peak;}
	candidate_uv=edge_uv+reach_uv*0.25;candidate=apply_bezel_length_gain(candidate_uv,BEZEL_TEX2D(s_bezel_source,candidate_uv).rgb);peak=max(candidate.r,max(candidate.g,candidate.b));
	if(peak>best_peak){best_uv=candidate_uv;source=candidate;best_peak=peak;}
	candidate_uv=edge_uv+reach_uv*0.5;candidate=apply_bezel_length_gain(candidate_uv,BEZEL_TEX2D(s_bezel_source,candidate_uv).rgb);peak=max(candidate.r,max(candidate.g,candidate.b));
	if(peak>best_peak){best_uv=candidate_uv;source=candidate;best_peak=peak;}
	candidate_uv=edge_uv+reach_uv;candidate=apply_bezel_length_gain(candidate_uv,BEZEL_TEX2D(s_bezel_source,candidate_uv).rgb);peak=max(candidate.r,max(candidate.g,candidate.b));
	if(peak>best_peak){best_uv=candidate_uv;source=candidate;best_peak=peak;}
	return source*GLOW_BRIGHTNESS_GAIN;
}
vec3 bezel_optical_source(vec2 edge_uv,vec2 reach_uv)
{
	vec3 source=AUX_TEX2D(s_optical,edge_uv).rgb;
	source=max(source,AUX_TEX2D(s_optical,edge_uv+reach_uv*0.125).rgb);
	source=max(source,AUX_TEX2D(s_optical,edge_uv+reach_uv*0.25).rgb);
	source=max(source,AUX_TEX2D(s_optical,edge_uv+reach_uv*0.5).rgb);
	return max(source,AUX_TEX2D(s_optical,edge_uv+reach_uv).rgb)*GLOW_BRIGHTNESS_GAIN;
}
vec3 bezel_axis_light(vec2 source_uv,vec2 axis)
{
	vec2 edge_uv=vector_geometry_uv(bezel_source_edge(source_uv,axis)),reach_uv=bezel_source_step(axis);
	vec3 edge_glow=u_glow_enable.x>0.0?shape_glow(bezel_bloom_source(edge_uv,reach_uv)):vec3_splat(0.0);
	return edge_glow+bezel_optical_source(edge_uv,reach_uv);
}
vec3 bezel_corner_light(vec2 source_uv)
{
	bool left=source_uv.x<0.5,top=source_uv.y<0.5;
	vec2 vertical_axis=left?vec2(0.0,1.0):vec2(1.0,-1.0);
	vec2 horizontal_axis=top?vec2(2.0,1.0):vec2(3.0,-1.0);
	vec2 content_min=bezel_source_min(),content_max=bezel_source_max();
	float vertical_distance=min(abs(source_uv.x-content_min.x),abs(content_max.x-source_uv.x));
	float horizontal_distance=min(abs(source_uv.y-content_min.y),abs(content_max.y-source_uv.y));
	// Floored at an absolute reach: the corner seam's width is a property of the corner, not of the
	// falloff distance, and a narrow band would otherwise shrink this blend away and expose it.
	float corner_blend=max(bezel_glow_width_px(),24.0*max(u_vec_res_scale.x,0.01))
		/max(min(u_target_dims.x,u_target_dims.y),1.0);
	float distance_delta=vertical_distance-horizontal_distance;
	if(distance_delta<=-corner_blend)return bezel_axis_light(source_uv,vertical_axis);
	if(distance_delta>=corner_blend)return bezel_axis_light(source_uv,horizontal_axis);
	vec3 vertical_light=bezel_axis_light(source_uv,vertical_axis);
	vec3 horizontal_light=bezel_axis_light(source_uv,horizontal_axis);
	return mix(vertical_light,horizontal_light,smoothstep(-corner_blend,corner_blend,distance_delta));
}
vec3 sample_defocused(vec2 uv)
{
	if(u_defocus.x==0.0&&u_defocus.y==0.0)return texture2D(s_base,uv).rgb;
	const vec2 C1=vec2(-1.60,0.25),C2=vec2(-1.00,-0.55),C3=vec2(-0.55,1.00),C4=vec2(-0.25,-1.60);
	const vec2 C5=vec2(0.25,1.60),C6=vec2(0.55,-1.00),C7=vec2(1.00,0.55),C8=vec2(1.60,-0.25);
	vec2 d=u_defocus.xy*vec2_splat(1.0/1024.0);vec3 b=texture2D(s_base,uv).rgb+texture2D(s_base,uv+C1*d).rgb+texture2D(s_base,uv+C2*d).rgb
		+texture2D(s_base,uv+C3*d).rgb+texture2D(s_base,uv+C4*d).rgb+texture2D(s_base,uv+C5*d).rgb+texture2D(s_base,uv+C6*d).rgb+texture2D(s_base,uv+C7*d).rgb+texture2D(s_base,uv+C8*d).rgb;
	return b*(1.0/9.0);
}
void main()
{
	float tube_active=tube_active_amount();
	vec2 tube_aspect_v=tube_aspect();vec2 tube_q=tube_quad_coord(v_texcoord0,tube_active);
	float tube_sd=tube_signed_distance_at(tube_q,tube_aspect_v,tube_active);
	// Evaluate both fwidth-based masks before any pixel-dependent return.
	float face=tube_face_factor_at(tube_sd,tube_active);
	vec3 phosphor_tint=max(u_phosphor_color.rgb,vec3_splat(0.0));
	vec3 bezel=vec3_splat(0.0);float band=bezel_band_at(tube_sd,tube_active);
	if(band>0.0)bezel=bezel_corner_light(emission_uv(v_texcoord0))*phosphor_tint*(band*max(u_bezel_glow_strength.x,0.0));
	// Apply after shape_glow so changing HDR Beam Peak does not reveal more of the nonlinear tail.
	float glow_compensation=max(u_hdr_glow_compensation.x,0.0);
	// The Vectrex chain alone opts in. Outside the glass only bezel light
	// survives. Keep the full composite even for fractional edge coverage.
	if(u_vx_skip_off_face.x>0.0 && face==0.0)
	{
		gl_FragColor=vec4(bezel*glow_compensation,1.0)*v_color0;
		return;
	}
	float vignette=tube_vignette_at(tube_q,tube_aspect_v,tube_active);
	vec2 emit_uv=vector_geometry_uv(emission_uv(v_texcoord0));
	bool emit_outside=emit_uv.x<0.0||emit_uv.x>1.0||emit_uv.y<0.0||emit_uv.y>1.0;vec3 base=emit_outside?vec3_splat(0.0):sample_defocused(emit_uv);
	float core_limit=u_masked_core_peak_emit.x;float core_peak=max(base.r,max(base.g,base.b));
	if(core_limit>0.0&&core_peak>core_limit)base*=core_limit/core_peak;
	// Rear print shadow. Room light reaches the phosphor only after crossing the plate, so where the
	// rear ink is opaque the tube face behind it is unlit - and because the light arrives at an angle
	// across an air gap, that unlit patch is DISPLACED from the ink itself. The displacement and the
	// penumbra are the same order here (a measured 3.5 mm gap at the centre opening to 7.5 mm at the
	// rim, against a room light of finite angular size), so what a viewer sees is a soft band beside
	// the print rather than a sharp copy of it.
	//
	// The gap follows the tube face: it is a paraboloid falling away from the flat plate, so the
	// offset and the softness both grow toward the rim. The sharp and blurred masks are mixed by the
	// same figure, which widens the penumbra outward without a second blur chain.
	//
	// Only the ambient pedestal is shadowed. The beam is emitted by the phosphor itself and casts no
	// shadow, which is also why this cannot live in the overlay composite: by then the two are summed.
	float vx_shadow=1.0;
	if(u_vx_shadow.x>0.0)
	{
		vec2 vx_r=tube_q*2.0;
		float vx_sag=clamp(dot(vx_r,vx_r),0.0,1.0);
		float vx_gap=u_vx_shadow.y*mix(1.0,u_vx_shadow.z,vx_sag);
		// Screen space, y downward, so "up" is negative: an azimuth of 45 degrees is the upper right.
		vec2 vx_dir=vec2(cos(u_vx_shadow.w),-sin(u_vx_shadow.w));
		vec2 vx_uv=u_vx_screen_rect.xy+v_texcoord0*u_vx_screen_rect.zw
			+vx_dir*vx_gap*u_vx_screen_rect.z;
		// ALPHA, not the premultiplied colour: the caster carries the surface print as well, whose
		// dark areas hold an RGB of nearly zero however opaque they are. The mask blend accumulates
		// true coverage in alpha, so that is the channel to read.
		float vx_cover=clamp(mix(texture2D(s_vx_ink,vx_uv).a,texture2D(s_vx_shadow,vx_uv).a,vx_sag),0.0,1.0);
		vx_shadow=mix(1.0,clamp(u_vx_shadow_ink.x,0.0,1.0),clamp(vx_cover*clamp(u_vx_shadow.x,0.0,1.0)*mix(1.0,max(u_vx_shadow_ink.y,0.0),vx_sag),0.0,1.0));
	}
	vec3 ambient=u_ambient_level.x*max(u_room_ambient.x,0.0)*0.001*u_ambient_color.rgb*u_ambient_output_scale.x*face*vignette*vx_shadow;
	vec3 glow=vec3_splat(0.0),optical=vec3_splat(0.0);
	if(!emit_outside){if(u_glow_enable.x>0.0)glow=shape_glow(texture2D(s_bloom,emit_uv).rgb*GLOW_BRIGHTNESS_GAIN);optical=AUX_TEX2D(s_optical,emit_uv).rgb*GLOW_BRIGHTNESS_GAIN;}
	// The gain is a uniform, so this branch is coherent across the whole draw. At zero - which is
	// the Vectrex chain's default - the exp and the sqrt inside length() were pure waste.
	float global_weight=0.0;
	if(u_convergence_global.z>0.0)
	{
		vec2 global_delta=(emit_uv-u_convergence_global.xy)*u_target_dims.xy;
		float global_sigma=max(u_convergence_global.w*0.5*length(u_target_dims.xy),1.0);
		global_weight=u_convergence_global.z*exp(-0.5*dot(global_delta,global_delta)/(global_sigma*global_sigma));
	}
	glow*=phosphor_tint;optical*=phosphor_tint;
	vec3 global_out=max(u_convergence_global_color.rgb,vec3_splat(0.0))*phosphor_tint*global_weight*face;
	vec3 composite=(base+(glow+optical)*glow_compensation)*face+ambient+(global_out+bezel)*glow_compensation;
	gl_FragColor=vec4(composite,1.0)*v_color0;
}
