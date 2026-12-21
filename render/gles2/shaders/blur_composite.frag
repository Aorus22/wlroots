/*
 * Composite the blurred backdrop back into the render pass and apply the
 * liquid-glass lens.
 *
 * The lens, specular and inner shadow are ported from
 * https://github.com/archisvaze/liquid-glass (MIT) so that the compositor
 * reproduces that look: a convex-squircle bezel that refracts the backdrop,
 * a thin saturated rim highlight at 60 degrees, and a blurred inset shadow.
 * The blur/grading helpers come from SceneFX (MIT), blur_effects.frag.
 *
 * All pixel-space uniforms (size, bezel, thickness) use the destination box
 * geometry. `tex` and `orig` are sampled in source-box normalized coordinates,
 * derived from src_origin/src_size.
 *
 * The shape of the glass is NOT rounded here: corner rounding belongs to the
 * client, and the client's own alpha (see `mask` below) already carries it.
 * The lens/specular geometry is therefore a plain box.
 */
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

varying vec2 v_texcoord;

uniform sampler2D tex;
uniform sampler2D orig;
uniform sampler2D mask;
uniform vec4 mask_src;

uniform float strength;
uniform float saturation;
uniform float brightness;
uniform float contrast;
uniform float noise;

uniform vec4 tint;
uniform float tint_strength;

uniform float refraction;
uniform float bezel;
uniform float thickness;
uniform float ior;
uniform float dispersion;
uniform float specular;
uniform float specular_saturation;
uniform float scale_ratio;
uniform float inner_shadow_blur;
uniform float inner_shadow_spread;
uniform vec4 inner_shadow_color;

uniform vec2 size; // full glass_box size, in pixels
uniform vec2 dst_origin; // dst_box.xy - glass_box.xy, in pixels
uniform vec2 dst_size; // dst_box size, in pixels

uniform vec2 src_origin; // dst_box.xy - src_box.xy, in pixels
uniform vec2 src_size; // src_box size, in pixels

/* [rain-glass] */
uniform float rain_enabled;
uniform float rain_time;
uniform float rain_intensity;
uniform float rain_drop_size;
uniform float rain_drop_speed;
uniform float force_opaque_mask;

/* [rain-glass] procedural animated raindrops + wet trails on frosted glass */
float rainHash12(vec2 p) {
	vec3 p3 = fract(vec3(p.xyx) * 0.1031);
	p3 += dot(p3, p3.yzx + 33.33);
	return fract((p3.x + p3.y) * p3.z);
}

vec2 rainHash22(vec2 p) {
	vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
	p3 += dot(p3, p3.yzx + 33.33);
	return fract((p3.xx + p3.yz) * p3.zy);
}

// Static condensation micro-droplets clinging to the glass
vec3 rainStaticLayer(vec2 uv, float t, float intensity) {
	vec2 gv = uv * 18.0;
	vec2 id = floor(gv);
	vec2 st = fract(gv) - 0.5;
	vec2 rnd = rainHash22(id);
	if (rnd.x > intensity) {
		return vec3(0.0);
	}
	vec2 pos = (rnd - 0.5) * 0.62;
	vec2 d = st - pos;
	if (abs(d.x) > 0.24 || abs(d.y) > 0.24) {
		return vec3(0.0);
	}
	float dist = length(d);
	float pulse = 0.55 + 0.45 * sin(t * 0.35 + rnd.y * 6.28318);
	float r = mix(0.09, 0.22, rnd.y) * pulse;
	float m = smoothstep(r, r * 0.35, dist);
	return vec3(d * m * 1.4, m * 0.65);
}

// Animated sliding raindrop + winding trail + trailing micro-beads
vec4 rainDropLayer(vec2 uv, float t, float intensity) {
	vec2 aspect = vec2(2.0, 1.0);
	vec2 gv = uv * aspect;
	float t_shift = t * 0.28;
	gv.y -= t_shift;
	vec2 id = floor(gv);
	float col_shift = rainHash12(vec2(id.x, 17.3));
	gv.y += col_shift;
	id = floor(gv);
	vec2 st = fract(gv) - 0.5;

	float n = rainHash12(id);
	if (n > intensity) {
		return vec4(0.0);
	}

	// Winding horizontal path down the glass (fast multiply instead of pow())
	float w = uv.y * 10.0 + n * 31.4159;
	float sw = sin(w);
	float sw2 = sw * sw;
	float sw6 = sw2 * sw2 * sw2;
	float x = (n - 0.5) * 0.72;
	x += (0.4 - abs(x)) * sin(3.0 * w) * sw6 * 0.45;

	// Early-out for pixels outside the drop/trail horizontal band (~72% of pixels)
	float dx = st.x - x;
	if (abs(dx) > 0.145) {
		return vec4(0.0);
	}

	// Stick-and-slide gravity cycle: drops cling, then accelerate downward
	float yt = t * 0.85 + n * 6.28318;
	float y = -sin(yt + sin(yt + sin(yt) * 0.5)) * 0.42;
	y -= st.x * st.x * 0.22;

	vec2 drop_pos = vec2(dx, st.y - y) / aspect;
	float drop_r = mix(0.042, 0.068, fract(n * 37.1));
	float drop = smoothstep(drop_r, drop_r * 0.42, length(drop_pos));

	// Trailing micro-beads left behind the sliding drop
	vec2 trail_pos = vec2(dx, st.y - t_shift) / aspect;
	trail_pos.y = (fract(trail_pos.y * 8.0) - 0.5) / 8.0;
	float trail = smoothstep(0.026, 0.010, length(trail_pos));

	// Wet fog-clearing trail above the drop (Y grows downwards in buffer space)
	float fog_trail = smoothstep(0.05, -0.05, drop_pos.y);
	fog_trail *= smoothstep(-0.5, y, st.y);
	trail *= fog_trail;
	fog_trail *= smoothstep(0.045, 0.022, abs(drop_pos.x));

	vec2 offs = drop * drop_pos * 1.65 + trail * trail_pos * 0.95;
	return vec4(offs, max(drop, trail * 0.85), fog_trail);
}

mat4 brightnessMatrix() {
	float b = brightness - 1.0;
	return mat4(1.0, 0.0, 0.0, 0.0,
		0.0, 1.0, 0.0, 0.0,
		0.0, 0.0, 1.0, 0.0,
		b, b, b, 1.0);
}

mat4 contrastMatrix() {
	float t = (1.0 - contrast) / 2.0;
	return mat4(contrast, 0.0, 0.0, 0.0,
		0.0, contrast, 0.0, 0.0,
		0.0, 0.0, contrast, 0.0,
		t, t, t, 1.0);
}

mat4 saturationMatrix() {
	vec3 luminance = vec3(0.3086, 0.6094, 0.0820) * (1.0 - saturation);
	vec3 red = vec3(luminance.x);
	red.x += saturation;
	vec3 green = vec3(luminance.y);
	green.y += saturation;
	vec3 blue = vec3(luminance.z);
	blue.z += saturation;
	return mat4(red, 0.0,
		green, 0.0,
		blue, 0.0,
		0.0, 0.0, 0.0, 1.0);
}

float noiseAmount(vec2 p) {
	vec3 p3 = fract(vec3(p.xyx) * 1689.1984);
	p3 += dot(p3, p3.yzx + 33.33);
	float hash = fract((p3.x + p3.y) * p3.z);
	return (mod(hash, 1.0) - 0.5) * noise;
}

// Signed distance to a box centered on the origin. The compositor does not
// round the glass: the client's alpha (the `mask` texture) is what gives the
// card its rounded corners, and the blur region is always a rectangle.
// C1-continuous smooth-max for interior corner distance (eliminates the
// 45-degree diagonal normal jump of sharp max(q.x, q.y) at corners).
float smax(float a, float b, float k) {
	float h = max(k - abs(a - b), 0.0) / max(k, 0.0001);
	return max(a, b) + h * h * k * 0.25;
}

float boxSDF(vec2 p, vec2 half_size) {
	vec2 q = abs(p) - half_size;
	return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);
}

float smoothInteriorSDF(vec2 p, vec2 half_size, float k) {
	vec2 q = abs(p) - half_size;
	return smax(q.x, q.y, k);
}

// Convex squircle height profile, as in the reference (SURFACE_FNS.convex_squircle).
float surfaceHeight(float t) {
	float s = 1.0 - t;
	return pow(1.0 - s * s * s * s, 0.25);
}

vec3 sampleGraded(vec3 c, vec2 local) {
	vec3 out_c = c;
	if (abs(brightness - 1.0) > 0.001 || abs(contrast - 1.0) > 0.001 ||
			abs(saturation - 1.0) > 0.001) {
		vec4 graded = brightnessMatrix() * contrastMatrix() *
			saturationMatrix() * vec4(out_c, 1.0);
		out_c = graded.rgb;
	}
	if (noise > 0.0001) {
		out_c += noiseAmount(local);
	}
	return out_c;
}

void main() {
	float glass_alpha = 1.0;
	if (mask_src.z > 0.0 && mask_src.w > 0.0) {
		float a = texture2D(mask,
			mask_src.xy + v_texcoord * mask_src.zw).a;
		// Skip pixels outside the surface (a == 0) and fully opaque pixels
		// (a == 1) that the client surface immediately overwrites on top.
		/* [force-transparency] keep opaque pixels when compositor forces window transparency */
		if (a <= 0.002 || (force_opaque_mask < 0.5 && a >= 0.996)) {
			discard;
		}
		glass_alpha = smoothstep(0.0, 0.7, a);
	}

	// Position within dst_box and full glass_box, in pixels. Y grows downwards.
	vec2 dst_local = v_texcoord * dst_size;
	vec2 local = dst_local + dst_origin;
	vec2 half_size = size * 0.5;

	float bezel_px = clamp(bezel, 1.0, min(half_size.x, half_size.y) - 1.0);
	float smooth_k = clamp(bezel_px, 8.0, min(half_size.x, half_size.y));

	float sd = boxSDF(local - half_size, half_size);
	float dist_from_edge = -sd;

	vec2 uv = (dst_local + src_origin) / src_size;

	float thickness_px = max(thickness, 0.0);

	vec2 normal = vec2(0.0);
	vec2 offset_px = vec2(0.0);

	if (sd <= 0.0 && refraction > 0.001 && thickness_px > 0.0 &&
			dist_from_edge < bezel_px) {
		// Smooth interior SDF gradient (outward normal) to avoid the
		// 45-degree diagonal crease without shifting the box edge inward.
		float eps = 0.5;
		vec2 grad = vec2(
			smoothInteriorSDF(local + vec2(eps, 0.0) - half_size, half_size, smooth_k) -
				smoothInteriorSDF(local - vec2(eps, 0.0) - half_size, half_size, smooth_k),
			smoothInteriorSDF(local + vec2(0.0, eps) - half_size, half_size, smooth_k) -
				smoothInteriorSDF(local - vec2(0.0, eps) - half_size, half_size, smooth_k));
		float grad_len = length(grad);
		normal = grad_len > 0.0001 ? grad / grad_len : vec2(0.0);

		float t = clamp(dist_from_edge / bezel_px, 0.0, 1.0);
		float h = surfaceHeight(t);
		float dt = 0.001;
		float dh = (surfaceHeight(min(t + dt, 1.0)) - h) / dt;

		/*
		 * Refraction profile straight from the reference implementation:
		 * eta = 1 / ior, refract the surface normal, and turn the tangent
		 * component into a displacement proportional to the glass thickness
		 * plus the height of the bezel at this point.
		 */
		float eta = 1.0 / max(ior, 1.0);
		float mag = sqrt(dh * dh + 1.0);
		float nx = -dh / mag;
		float ny = -1.0 / mag;
		float k = 1.0 - eta * eta * (1.0 - ny * ny);
		float sq = sqrt(max(k, 0.0));
		float rx = -(eta * ny + sq) * nx;
		float ry = eta - (eta * ny + sq) * ny;
		float disp = rx * ((h * bezel_px + thickness_px) / max(ry, 0.001));

		offset_px = -normal * disp * clamp(scale_ratio, 0.0, 2.0);
		offset_px *= clamp(refraction, 0.0, 1.0);
	}

	// Chromatic dispersion: skip 3x texture lookup when there is no lens offset.
	vec3 blur;
	float disp = clamp(dispersion, 0.0, 1.0) * 0.5;
	if (disp > 0.0005 && (offset_px.x != 0.0 || offset_px.y != 0.0)) {
		vec2 uv_r = clamp(uv + offset_px * (1.0 - disp) / src_size, 0.0, 1.0);
		vec2 uv_g = clamp(uv + offset_px / src_size, 0.0, 1.0);
		vec2 uv_b = clamp(uv + offset_px * (1.0 + disp) / src_size, 0.0, 1.0);
		blur = vec3(
			texture2D(tex, uv_r).r,
			texture2D(tex, uv_g).g,
			texture2D(tex, uv_b).b);
	} else {
		vec2 uv_g = clamp(uv + offset_px / src_size, 0.0, 1.0);
		blur = texture2D(tex, uv_g).rgb;
	}
	vec3 color = sampleGraded(blur, local);

	/*
	 * Specular: a thin rim highlight, brightest 1px inside the edge where the
	 * normal lines up with the 60 degree light. The band is the saturated
	 * backdrop plus a white line, as in the reference.
	 */
	if (sd <= 0.0 && specular > 0.001 && dist_from_edge < 2.0) {
		vec2 sv = vec2(cos(1.0471976), sin(1.0471976));
		float edge = sqrt(max(0.0, 1.0 - (1.0 - dist_from_edge) *
			(1.0 - dist_from_edge)));
		float coeff = abs(dot(normal, sv)) * edge;
		float luma = dot(blur, vec3(0.299, 0.587, 0.114));
		vec3 saturated = mix(vec3(luma), blur,
			max(specular_saturation, 1.0));
		color = mix(color, saturated,
			clamp(coeff * coeff * specular, 0.0, 1.0));
		color = mix(color, vec3(1.0), clamp(coeff * specular, 0.0, 1.0));
	}

	/*
	 * Inner shadow: the reference's `box-shadow: inset 0 0 <blur> <spread>
	 * <color>`, i.e. a soft band along the inside of the edge.
	 */
	if (sd <= 0.0 && inner_shadow_color.a > 0.0 &&
			inner_shadow_blur > 0.0) {
		float band = 1.0 - smoothstep(inner_shadow_spread,
			inner_shadow_spread + inner_shadow_blur, dist_from_edge);
		color = mix(color, inner_shadow_color.rgb,
			clamp(band, 0.0, 1.0) * inner_shadow_color.a);
	}

	// Mix with the unblurred backdrop only when strength < 1.0.
	if (strength < 0.999) {
		vec3 base = texture2D(orig, uv).rgb;
		color = mix(base, color, clamp(strength, 0.0, 1.0));
	}


	/* [rain-glass] raindrops & trails refracting sharp backdrop through frosted glass */
	if (rain_enabled > 0.5 && rain_intensity > 0.001) {
		float dsize = max(rain_drop_size, 4.0);
		vec2 r_uv = local / (dsize * 11.5);
		float rt = rain_time * max(rain_drop_speed, 0.0);
		float rint = clamp(rain_intensity, 0.0, 1.0);

		vec3 s_layer = rainStaticLayer(r_uv, rt, rint * 0.9);
		vec4 l1 = rainDropLayer(r_uv, rt, rint);
		vec4 l2 = rainDropLayer(r_uv * 1.55 + vec2(3.71, 1.93), rt * 1.18 + 4.2, rint * 0.85);

		vec2 r_offs = s_layer.xy * 0.35 + l1.xy + l2.xy * 0.72;
		float r_mask = clamp(max(max(s_layer.z, l1.z), l2.z), 0.0, 1.0);
		float r_trail = clamp(max(l1.w, l2.w * 0.75), 0.0, 1.0);

		if (r_mask > 0.001 || r_trail > 0.001) {
			vec2 refract_px = r_offs * (dsize * 5.2);
			vec2 rain_uv = clamp(uv - refract_px / max(src_size, vec2(1.0)), 0.0, 1.0);
			vec3 sharp = sampleGraded(texture2D(orig, rain_uv).rgb, local);

			// Droplets act as clear water lenses; wet trails partially clear the fog
			float clear_mix = clamp(r_mask * 0.92 + r_trail * 0.42, 0.0, 1.0);
			color = mix(color, sharp, clear_mix);

			// Subtle 3D specular highlight (top-left) and rim shadow (bottom-right)
			float spec = smoothstep(0.008, 0.042, dot(r_offs, vec2(-0.707, -0.707))) * r_mask;
			float rim = smoothstep(0.008, 0.045, dot(r_offs, vec2(0.707, 0.707))) * r_mask;
			color = clamp(color + vec3(0.30, 0.33, 0.36) * spec, 0.0, 1.0);
			color *= (1.0 - 0.16 * rim);
		}
	}

	// Straight tint, its alpha scales the blending amount.
	if (tint_strength > 0.001 && tint.a > 0.001) {
		color = mix(color, tint.rgb, clamp(tint_strength * tint.a, 0.0, 1.0));
	}

	/*
	 * Use the client surface's own alpha as the glass shape. It is the only
	 * source that matches the card exactly (including its anti-aliased edge
	 * and corner radius); drawing a rounded rect from the blur region instead
	 * leaves a one-pixel bright line wherever the two shapes disagree.
	 *
	 * The drop shadow the shell paints around its card is not a problem here:
	 * it lies outside the blur region the client declared, and the composite
	 * is clipped to that region.
	 */
	gl_FragColor = vec4(color, glass_alpha);
}
