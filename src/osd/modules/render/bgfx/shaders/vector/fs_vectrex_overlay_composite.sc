$input v_color0, v_texcoord0

// license:BSD-3-Clause
// copyright-holders:okaz-code
// The two mask targets are ordinary sRGB layout artwork.  CRT inputs are already linear.

#include "common.sh"

SAMPLER2D(s_screen, 0);
SAMPLER2D(s_diffused, 1);
SAMPLER2D(s_white, 2);
SAMPLER2D(s_color, 3);
// Penumbra copy of the rear white ink. s_white above is the sharp one.
SAMPLER2D(s_vx_shadow, 4);
// Rear ink UNION surface print, the plate's full shadow caster. Kept apart from s_white, which is
// the rear white ink alone and drives the optical model.
SAMPLER2D(s_vx_caster, 5);

uniform vec4 u_overlay_params0; // x=seed nits, y=white transmission, z=white reflectance, w=resin diffusion strength
uniform vec4 u_overlay_params1; // x=ambient, y=paper white nits, z=colour optical density, w=colour resin glow
uniform vec4 u_overlay_params2; // x=dark level, y=highlight bleach, z=highlight knee, w=highlight curve
uniform vec4 u_vx_screen_rect;  // xy = tube face origin in window UV, zw = its size
uniform vec4 u_vx_shadow;       // x = strength, y = centre gap (fraction of face width), z = rim scale, w = azimuth
uniform vec4 u_vx_shadow_ink;   // x = rear white transmission, y = rim gain on the strength

void main()
{
	vec3 screen = texture2D(s_screen, v_texcoord0).rgb * u_overlay_params0.x;
	vec3 diffused = texture2D(s_diffused, v_texcoord0).rgb * u_overlay_params0.x;
	vec4 white_ink = texture2D(s_white, v_texcoord0);
	vec4 color_ink = texture2D(s_color, v_texcoord0);

	float white_mask = saturate(white_ink.a);
	// Light entering the transparent resin spreads laterally.  Under rear white ink, retain the
	// sharp beam but mix in the broad resin-scattered component before applying transmission.
	vec3 white_transmitted = mix(screen, diffused, u_overlay_params0.w) * u_overlay_params0.y;
	vec3 transmitted = mix(screen, white_transmitted, white_mask);

	// The scattered light is intercepted by the rear white ink and re-radiated toward the viewer.
	// Convert coloured phosphor energy to a neutral reflected-white term, matching the real plate's
	// visibly glowing white print rather than merely blurring/dimming the vector behind it.  That
	// path leaves through the resin once, like the CRT light itself.  Room light reflected by the
	// same ink is the exception: it crosses the resin on the way in as well, so it is held
	// unfiltered here and given its extra pass where the layers are summed.
	float scatter_luma = dot(diffused, vec3(0.2126, 0.7152, 0.0722));
	vec3 resin_white_glow = vec3_splat(scatter_luma * u_overlay_params0.w * white_mask);
	vec3 reflected_white = vec3_splat(u_overlay_params1.y * u_overlay_params1.x
		* u_overlay_params0.z * white_mask);

	// The role-tagged colour element is consumed here and is NOT drawn again as ordinary
	// artwork, so its layout blend mode never applies on this path; the untagged surface-print
	// element is what stays visible in ambient light.  Density decouples the optical filtering
	// from the alpha that the same element would use as a plain artwork fallback.
	//
	// The ink RGB is the resin transmission at unit optical density.  Absorption follows
	// Beer-Lambert, so transmission through density d is base^d.  The previous lerp toward
	// the ink colour saturated at exactly the ink colour once d reached 1 and could not
	// express a denser plate, and below 1 it thinned the tint linearly instead of
	// exponentially, so the control did not behave as a density.  Density is therefore no
	// longer clamped; coverage keeps the clamped value for the terms that describe how much
	// of the pixel is resin rather than how deeply it absorbs.
	float resin_density = max(0.0, color_ink.a * u_overlay_params1.z);
	float resin_coverage = saturate(resin_density);
	vec3 color_srgb = color_ink.rgb / max(color_ink.a, 0.00001);
	vec3 color_linear = pow(max(color_srgb, vec3_splat(0.0)), vec3_splat(2.2));

	// Dense CRT light visually bleaches the resin filter toward white.  Keep the unlit area dark,
	// begin the release at the configurable knee, and use a sub-linear default curve so ordinary
	// vectors already receive some release while HDR peaks approach the configured maximum.
	float source_level = saturate(max(max(screen.r, screen.g), screen.b) / max(u_overlay_params0.x, 1.0));
	float highlight_t = saturate((source_level - u_overlay_params2.z) / max(1.0 - u_overlay_params2.z, 0.0001));
	float highlight_release = u_overlay_params2.y * pow(highlight_t, u_overlay_params2.w);
	float dynamic_density = resin_density * (1.0 - highlight_release);
	// pow() needs a positive base: a channel authored as fully absorbing would otherwise
	// evaluate pow(0.0, 0.0) at zero density, which is undefined.  The floor sits 100 dB
	// below white, far under anything the display can resolve.
	vec3 absorbing = max(color_linear, vec3_splat(1.0e-5));
	vec3 color_filter = pow(absorbing, vec3_splat(dynamic_density));
	// The same transmission without the highlight release, for the terms that describe the
	// plate rather than light passing through it.  A floor that brightened wherever the beam
	// bleached the resin would not be a floor.  Kept as its own pow rather than chained off
	// color_filter so a fully released highlight cannot reach pow(0.0, 0.0).
	vec3 static_filter = pow(absorbing, vec3_splat(resin_density));

	// Only light spread beyond the sharp source reaches the resin back surface.  A sub-linear
	// response lifts the very weak scatter around ordinary vectors, while saturate caps an HDR
	// overload so it cannot look like coloured light emitted directly from the front surface.
	vec3 spread_only = max(diffused - screen, vec3_splat(0.0));
	float spread_luma = dot(spread_only, vec3(0.2126, 0.7152, 0.0722));
	float spread_normalized = spread_luma / max(u_overlay_params0.x, 1.0);
	float backscatter_response = pow(saturate(spread_normalized), 0.55);
	// Backscatter is generated inside the resin and has to climb back out through it, so a denser
	// plate must generate less of it. resin_coverage cannot express that - it saturates at a density
	// of one, so every plate from there up generated the same scatter and only the single outbound
	// pass of color_filter told them apart. Weight the generation by the plate's own transmission as
	// well, so density acts on both ends and the areas meant to read as opaque stop sitting on a
	// grey scatter floor.
	float plate_transmission = dot(static_filter, vec3(0.2126, 0.7152, 0.0722));
	float backscatter_nits = u_overlay_params0.x * 0.08 * u_overlay_params1.w
		* backscatter_response * resin_coverage * plate_transmission;
	vec3 resin_backscatter = vec3_splat(backscatter_nits);

	// Backscatter is neutral where it is generated, then traverses the coloured resin with all
	// other rear-surface light.  This keeps the phenomenon behind the plate rather than adding a
	// vivid pre-coloured emission after transmission.
	// Every rear-surface term crosses the resin once on its way out, applied below.  Ambient light
	// reflected off the white ink crossed it on the way in too, so it takes the filter twice in
	// total and gets its inbound pass here.  Without this the unlit print reads as the plate's
	// single-pass transmission, while a real plate on a white ground shows the square of it.
	vec3 behind_resin = transmitted + resin_white_glow + resin_backscatter
		+ reflected_white * color_filter;
	// Unlit resin, coloured by the plate as it actually is.  Using color_linear here coloured it
	// by the transmission at unit density however dense the plate was set, so the floor stayed
	// at single-pass brightness and washed out: at a density of six it came out about six times
	// too bright and far too desaturated, and it dominated everything else in an unlit area.
	// Room light is what makes an unlit plate visible at all, so the floor scales with it. It used
	// to be an absolute level, which meant turning the light down left the dark parts of the
	// overlay exactly as bright as before - the one place a viewer expects a light control to work.
	// The unlit plate is shadowed too, and it is the term that matters. Where the rear is clear the
	// room light does not stop at the resin - it carries on to the phosphor and comes back, so this
	// floor stands for resin scatter AND that return path. The phosphor's own pedestal inside
	// `transmitted` was already shadowed in Glow Combine, but on the shipped calibration it is 0.075
	// nits against this floor's ~14.7, so shadowing only that changed the picture by half a percent
	// and was invisible. reflected_white is deliberately left alone: that is room light bouncing off
	// the ink itself, and the ink cannot shade what lands on it.
	//
	// Same construction as Glow Combine's, in window UV, which is what this pass already works in.
	// The sagitta is taken from the position inside the tube face rather than the distortion field -
	// this pass has no tube geometry - which is the same paraboloid to the accuracy that matters here.
	float vx_shadow = 1.0;
	if (u_vx_shadow.x > 0.0 && u_vx_screen_rect.z > 0.0)
	{
		vec2 vx_face = (v_texcoord0 - u_vx_screen_rect.xy) / max(u_vx_screen_rect.zw, vec2_splat(1.0e-6));
		vec2 vx_r = (vx_face - vec2_splat(0.5)) * 2.0;
		float vx_sag = clamp(dot(vx_r, vx_r), 0.0, 1.0);
		float vx_gap = u_vx_shadow.y * mix(1.0, u_vx_shadow.z, vx_sag);
		vec2 vx_dir = vec2(cos(u_vx_shadow.w), -sin(u_vx_shadow.w));
		vec2 vx_uv = v_texcoord0 + vx_dir * vx_gap * u_vx_screen_rect.z;
		float vx_cover = clamp(mix(texture2D(s_vx_caster, vx_uv).a, texture2D(s_vx_shadow, vx_uv).a, vx_sag), 0.0, 1.0);
		vx_shadow = mix(1.0, clamp(u_vx_shadow_ink.x, 0.0, 1.0),
			clamp(vx_cover * clamp(u_vx_shadow.x, 0.0, 1.0)
				* mix(1.0, max(u_vx_shadow_ink.y, 0.0), vx_sag), 0.0, 1.0));
	}
	// Room light crosses the resin on the way in and again on the way out.
	vec3 dark_resin = static_filter * static_filter
		* (u_overlay_params1.y * u_overlay_params1.x * u_overlay_params2.x * resin_coverage) * vx_shadow;
	gl_FragColor = vec4(behind_resin * color_filter + dark_resin, 1.0) * v_color0;
}
