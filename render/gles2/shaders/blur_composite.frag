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
uniform float opaque_glass; /* [mica] */
uniform float corner_top_radius;
uniform float corner_bottom_radius;
/* [tahoe-glass] */
uniform float clear_glass;
uniform float adaptive_tint;
uniform float adaptive_darken;
uniform float rim_crispness;
uniform float rim_dynamic;
uniform float meniscus;
uniform float top_sheen;
uniform float corner_radius;

/* [snow-glass] */
uniform float snow_enabled;
uniform float snow_time;
uniform float snow_intensity;
uniform float snow_frost;
uniform float snow_cap;
uniform float snow_cap_height;

/* [snow-glass] procedural frost crystals, top-edge snow cap, and subtle snow flecks */
float snowHash11(float p) {
	p = fract(p * 0.1031);
	p *= p + 33.33;
	p *= p + p;
	return fract(p);
}

float snowHash12(vec2 p) {
	vec3 p3 = fract(vec3(p.xyx) * 0.1031);
	p3 += dot(p3, p3.yzx + 33.33);
	return fract((p3.x + p3.y) * p3.z);
}

float snowNoise1D(float x) {
	float i = floor(x);
	float f = fract(x);
	float u = f * f * (3.0 - 2.0 * f);
	return mix(snowHash11(i), snowHash11(i + 1.0), u);
}

float snowNoise2D(vec2 p) {
	vec2 i = floor(p);
	vec2 f = fract(p);
	vec2 u = f * f * (3.0 - 2.0 * f);
	float a = snowHash12(i);
	float b = snowHash12(i + vec2(1.0, 0.0));
	float c = snowHash12(i + vec2(0.0, 1.0));
	float d = snowHash12(i + vec2(1.0, 1.0));
	return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

// Bumpy organic snowdrift height profile along x (in pixels)
float snowDriftProfile(float x, float w, float max_h) {
	if (w < 24.0 || max_h <= 0.5) {
		return 0.0;
	}
	float edge_taper = smoothstep(0.0, min(22.0, w * 0.16), x)
		* smoothstep(0.0, min(22.0, w * 0.16), w - x);
	float n1 = snowNoise1D(x * 0.022 + 3.1);
	float n2 = snowNoise1D(x * 0.068 + 11.7) * 0.45;
	float n3 = snowNoise1D(x * 0.165 + 27.3) * 0.20;
	float mound = clamp((n1 + n2 + n3) / 1.42, 0.0, 1.0);
	return max_h * (0.28 + 0.72 * mound) * edge_taper;
}

// Crystalline rime frost pattern near edges/corners
float snowFrostMask(vec2 pos, vec2 sz, float strength) {
	if (strength <= 0.001 || sz.x < 32.0 || sz.y < 24.0) {
		return 0.0;
	}
	float d_left = pos.x;
	float d_right = sz.x - pos.x;
	float d_top = pos.y;
	float d_bottom = sz.y - pos.y;
	float d_edge = min(min(d_left, d_right), min(d_top, d_bottom));

	// Corners freeze deeper than straight edges (matches frosted glass rime)
	vec2 corner_d = vec2(min(d_left, d_right), min(d_top, d_bottom));
	float reach = mix(18.0, 68.0, strength);
	if (d_edge > reach * 1.45) {
		return 0.0;
	}
	float corner_boost = 1.0 - smoothstep(0.0, reach * 1.65, length(corner_d));
	float edge_zone = 1.0 - smoothstep(0.0, reach * 0.62, d_edge);
	float base_zone = clamp(max(edge_zone * 0.72, corner_boost * 1.05), 0.0, 1.0);
	if (base_zone <= 0.001) {
		return 0.0;
	}

	// Dendritic + crystalline ice grain (2 fast octaves + fine sparkle)
	float c1 = snowNoise2D(pos * 0.085);
	float c2 = snowNoise2D(pos * 0.24 + vec2(c1 * 2.2, -c1 * 1.7));
	float crystal = smoothstep(0.28, 0.78, c1 * 0.55 + c2 * 0.45);
	float grain = snowHash12(floor(pos * 0.75));
	float rime = base_zone * (0.45 + 0.55 * crystal) + base_zone * base_zone * grain * 0.24;
	return clamp(rime * strength, 0.0, 0.92);
}

// Soft falling snow fleck behind frosted glass
float snowBlurFleckLayer(vec2 px, float cell, float fall_speed, float t, float seed, float intensity) {
	vec2 p = vec2(px.x + sin(px.y * 0.015 + t * 0.9 + seed) * 10.0, px.y - t * fall_speed);
	vec2 gv = p / cell;
	vec2 id = floor(gv);
	vec2 st = fract(gv) - 0.5;
	float n = snowHash12(id + vec2(seed * 17.3, seed * 9.1));
	if (n > intensity * 0.45) {
		return 0.0;
	}
	vec2 off = (vec2(fract(n * 31.7), fract(n * 73.1)) - 0.5) * 0.58;
	vec2 d = st - off;
	float r = mix(0.07, 0.16, fract(n * 53.9));
	float dist2 = dot(d, d);
	if (dist2 > r * r) {
		return 0.0;
	}
	return smoothstep(r, r * 0.2, sqrt(dist2)) * mix(0.25, 0.65, fract(n * 19.3));
}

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

float roundBoxSDF(vec2 p, vec2 half_size, float r) {
	vec2 d = abs(p) - (half_size - r);
	return length(max(d, 0.0)) + min(max(d.x, d.y), 0.0) - r;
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
		/* [mica] blurred wallpaper replaces whatever is behind the window */
		if (opaque_glass > 0.5) {
			/* Alpha edge antialiasing: normalise by the 3x3 neighbourhood so a
			 * partially covered edge pixel gets partial glass instead of the
			 * near-binary threshold (jagged rounded corners on low-alpha chrome). */
			vec2 mstep = mask_src.zw / max(dst_size, vec2(1.0));
			vec2 mbase = mask_src.xy + v_texcoord * mask_src.zw;
			float amax = a;
			float amin = a;
			for (int mi = -1; mi <= 1; mi++) {
				for (int mj = -1; mj <= 1; mj++) {
					float na = texture2D(mask, mbase + vec2(float(mi), float(mj)) * mstep).a;
					amax = max(amax, na);
					amin = min(amin, na);
				}
			}
			float cov = clamp(a / max(amax, 0.002), 0.0, 1.0);
			glass_alpha = mix(cov, 1.0, smoothstep(0.0, 0.02, amin));
		} else if (clear_glass > 0.5) {
			/* [tahoe-glass] full anti-aliased coverage for low-alpha clear cards,
			 * while rejecting faint drop-shadow/padding halos (amax < ~0.036) so
			 * popover shadows never bleed as glass lines across widgets behind them. */
			vec2 mstep = mask_src.zw / max(dst_size, vec2(1.0));
			vec2 mbase = mask_src.xy + v_texcoord * mask_src.zw;
			float amax = a;
			float amin = a;
			for (int mi = -1; mi <= 1; mi++) {
				for (int mj = -1; mj <= 1; mj++) {
					float na = texture2D(mask, mbase + vec2(float(mi), float(mj)) * mstep).a;
					amax = max(amax, na);
					amin = min(amin, na);
				}
			}
			float body_gate = smoothstep(0.020, 0.042, amax);
			if (body_gate <= 0.001) {
				discard;
			}
			float cov = clamp(a / max(amax, 0.04), 0.0, 1.0);
			glass_alpha = mix(cov, 1.0, smoothstep(0.020, 0.048, amin)) * body_gate;
		}
	}

	// Position within dst_box and full glass_box, in pixels. Y grows downwards.
	vec2 dst_local = v_texcoord * dst_size;
	vec2 local = dst_local + dst_origin;
	/* [mica] clip glass to rounded window corners when configured */
	float rt = min(corner_top_radius, min(size.x * 0.5, size.y * 0.5));
	float rb = min(corner_bottom_radius, min(size.x * 0.5, size.y * 0.5));
	if (rt > 0.5 && local.y < rt) {
		float dy = rt - local.y;
		if (local.x < rt) {
			float d = length(vec2(rt - local.x, dy)) - rt;
			glass_alpha *= (1.0 - smoothstep(-0.75, 0.75, d));
		} else if (local.x > size.x - rt) {
			float d = length(vec2(local.x - (size.x - rt), dy)) - rt;
			glass_alpha *= (1.0 - smoothstep(-0.75, 0.75, d));
		}
	}
	if (rb > 0.5 && local.y > size.y - rb) {
		float dy = local.y - (size.y - rb);
		if (local.x < rb) {
			float d = length(vec2(rb - local.x, dy)) - rb;
			glass_alpha *= (1.0 - smoothstep(-0.75, 0.75, d));
		} else if (local.x > size.x - rb) {
			float d = length(vec2(local.x - (size.x - rb), dy)) - rb;
			glass_alpha *= (1.0 - smoothstep(-0.75, 0.75, d));
		}
	}
	if (glass_alpha <= 0.001) {
		discard;
	}
	vec2 half_size = size * 0.5;

	float bezel_px = clamp(bezel, 1.0, min(half_size.x, half_size.y) - 1.0);
	float smooth_k = clamp(bezel_px, 8.0, min(half_size.x, half_size.y));

	/* [tahoe-glass] SSD client surface (flat top joined to titlebar, rounded bottom)
	 * or squared (maximized/fullscreen/tiled) toplevel (corner_top_radius < 0):
	 * extend virtual top edge above y=0 so top corners stay square and no glass rim
	 * or refraction seam appears right underneath the SSD titlebar. */
	bool squared_win = (corner_top_radius < -0.5);
	bool ssd_joined = squared_win || (corner_top_radius <= 0.5 && corner_bottom_radius > 0.5);
	float top_pad = ssd_joined ? (bezel_px * 1.5 + 32.0) : 0.0;
	vec2 sdf_half = half_size + vec2(0.0, top_pad * 0.5);
	vec2 centered = (local + vec2(0.0, top_pad)) - sdf_half;
	bool tahoe_mode = (clear_glass > 0.5 || rim_dynamic > 0.001);
	float eff_r = squared_win
		? 0.0
		: (ssd_joined
			? corner_bottom_radius
			: (corner_radius > 0.5
				? corner_radius
				: (max(corner_top_radius, corner_bottom_radius) > 0.5
					? max(corner_top_radius, corner_bottom_radius)
					: (tahoe_mode ? min(18.0, min(half_size.x, half_size.y)) : 0.0))));
	float sdf_r = clamp(eff_r, 0.0, min(half_size.x, half_size.y));
	float sd = sdf_r > 0.5 ? roundBoxSDF(centered, sdf_half, sdf_r)
		: boxSDF(centered, sdf_half);
	float dist_from_edge = max(-sd, 0.0);

	/* [tahoe-glass] analytic SDF anti-aliasing on rounded glass corners & edges
	 * (Hyprland/SceneFX style: never rely on non-AA integer wl_region strips). */
	if (tahoe_mode && sdf_r > 0.5 && !ssd_joined) {
		glass_alpha *= (1.0 - smoothstep(-0.75, 0.75, sd));
		if (glass_alpha <= 0.001) {
			discard;
		}
	}

	vec2 uv = (dst_local + src_origin) / src_size;

	float thickness_px = max(thickness, 0.0);

	vec2 normal = vec2(0.0);
	vec2 offset_px = vec2(0.0);
	float bz_tahoe = clamp(bezel_px * 1.35, 1.0, min(half_size.x, half_size.y));

	/* [tahoe-glass] analytic rounded-box outward normal (sub-pixel smooth corners,
	 * zero discrete ring stepping or inner-frame discontinuities). */
	if (sd <= 0.0 && (tahoe_mode || dist_from_edge < bezel_px * 1.2 || dist_from_edge < 6.0)) {
		if (sdf_r > 0.5) {
			vec2 d2 = abs(centered) - (sdf_half - sdf_r);
			vec2 sg = vec2(centered.x >= 0.0 ? 1.0 : -1.0,
				centered.y >= 0.0 ? 1.0 : -1.0);
			vec2 m = max(d2, 0.0);
			normal = (length(m) > 1e-4)
				? normalize(m) * sg
				: ((d2.x > d2.y) ? vec2(sg.x, 0.0) : vec2(0.0, sg.y));
		} else {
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
		}
	}

	if (sd <= 0.0 && refraction > 0.001 && thickness_px > 0.0) {
		if (tahoe_mode) {
			if (dist_from_edge < bz_tahoe) {
				/* [tahoe-glass] MacShell C2-continuous convex squircle bezel */
				float u = clamp(dist_from_edge / bz_tahoe, 0.0, 1.0);
				float om = 1.0 - u;
				float om4 = om * om * om * om;
				float slope = (om * om * om) / pow(max(1.0 - om4, 1e-3), 0.75);
				slope = min(slope, 6.0);
				vec3 n3 = normalize(vec3(normal * slope, 1.0));
				float eta = 1.0 / max(ior, 1.01);
				vec3 rd = refract(vec3(0.0, 0.0, -1.0), n3, eta);
				offset_px = (rd.xy / max(-rd.z, 0.25)) * thickness_px
					* clamp(scale_ratio, 0.0, 2.0) * clamp(refraction, 0.0, 1.0);
			}
		} else if (dist_from_edge < bezel_px) {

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
	/* [tahoe-glass] crisp rim: smoothly clarify refracted backdrop near curved bezel */
	float rim_bz = tahoe_mode ? bz_tahoe : bezel_px;
	if (sd <= 0.0 && rim_crispness > 0.001 && dist_from_edge < rim_bz) {
		float rc = 1.0 - smoothstep(0.0, rim_bz, dist_from_edge);
		float rim_clear = rc * rc * clamp(rim_crispness, 0.0, 1.0) * 0.85;
		if (rim_clear > 0.001) {
			vec3 sharp_r;
			if (disp > 0.0005 && (offset_px.x != 0.0 || offset_px.y != 0.0)) {
				vec2 uv_r = clamp(uv + offset_px * (1.0 - disp) / src_size, 0.0, 1.0);
				vec2 uv_g = clamp(uv + offset_px / src_size, 0.0, 1.0);
				vec2 uv_b = clamp(uv + offset_px * (1.0 + disp) / src_size, 0.0, 1.0);
				sharp_r = vec3(
					texture2D(orig, uv_r).r,
					texture2D(orig, uv_g).g,
					texture2D(orig, uv_b).b);
			} else {
				vec2 uv_g = clamp(uv + offset_px / src_size, 0.0, 1.0);
				sharp_r = texture2D(orig, uv_g).rgb;
			}
			blur = mix(blur, sharp_r, rim_clear);
		}
	}

	vec3 color = sampleGraded(blur, local);

	/* [tahoe-glass] apply adaptive tint before specular rim so dark backdrops
	 * stay crystal clear (no milky wash) and the hairline highlight gleams on top. */
	if (tahoe_mode) {
		if (tint_strength > 0.001 && tint.a > 0.001) {
			float eff_tint = tint_strength * tint.a;
			if (adaptive_tint > 0.001) {
				float l = dot(color, vec3(0.2126, 0.7152, 0.0722));
				float tint_l = dot(tint.rgb, vec3(0.2126, 0.7152, 0.0722));
				float is_dark = tint_l < 0.5 ? 1.0 : 0.0;
				float lw = smoothstep(0.20, 0.80, l);
				float adapt = mix(is_dark > 0.5 ? 0.50 : 0.35,
					is_dark > 0.5 ? 1.25 : 1.05, lw);
				eff_tint *= mix(1.0, adapt, clamp(adaptive_tint, 0.0, 1.0));
			}
			color = mix(color, tint.rgb, clamp(eff_tint, 0.0, 1.0));
		}
	}

	/* [tahoe-glass] adaptive luminance clamping (smoky darkening):
	 * smoothly clamp bright backdrops in Dark Mode so light text remains
	 * legible over white pages while dark backdrops stay crystal clear. */
	if (adaptive_darken > 0.001) {
		float lum = dot(color, vec3(0.2126, 0.7152, 0.0722));
		float d = clamp(adaptive_darken, 0.0, 1.0);
		float bright = smoothstep(0.20, 0.82, lum);
		float max_lum = mix(1.0, 0.16, pow(max(d, 0.0001), 0.85));
		float eff_lum = mix(lum, min(lum, max_lum), bright);
		float scale = lum > 0.001 ? (eff_lum / lum) : 1.0;
		vec3 clamped = color * scale;
		vec3 smoke_tint = vec3(0.06, 0.065, 0.08);
		color = mix(clamped, smoke_tint, bright * d * 0.22);
	}

	/* [tahoe-glass] subtle top-edge light catch across glass slab */
	if (!ssd_joined && top_sheen > 0.001) {
		float ty = clamp(local.y / max(size.y, 1.0), 0.0, 1.0);
		float sheen_k = (1.0 - ty) * (1.0 - ty);
		color += sheen_k * 0.025 * clamp(top_sheen, 0.0, 1.0);
	}

	/*
	 * Specular: a thin rim highlight, brightest 1px inside the edge where the
	 * normal lines up with the 60 degree light. The band is the saturated
	 * backdrop plus a white line, as in the reference.
	 */
	float dyn_k = clamp(rim_dynamic, 0.0, 1.0);
	if (sd <= 0.0 && specular > 0.001 && dyn_k < 0.999 && dist_from_edge < 2.0) {
		float classic_spec = specular * (1.0 - dyn_k);
		vec2 sv = vec2(cos(1.0471976), sin(1.0471976));
		float edge = sqrt(max(0.0, 1.0 - (1.0 - dist_from_edge) *
			(1.0 - dist_from_edge)));
		float coeff = abs(dot(normal, sv)) * edge;
		float luma = dot(blur, vec3(0.299, 0.587, 0.114));
		vec3 saturated = mix(vec3(luma), blur,
			max(specular_saturation, 1.0));
		color = mix(color, saturated,
			clamp(coeff * coeff * classic_spec, 0.0, 1.0));
		color = mix(color, vec3(1.0), clamp(coeff * classic_spec, 0.0, 1.0));
	}

	/* [tahoe-glass] razor-thin directional hairline rim (Apple Liquid Glass / MacShell):
	 * bright on diagonal top-left & softer bottom-right corners, crisp 1px edge on straights. */
	if (sd <= 0.0 && specular > 0.001 && dyn_k > 0.001 && dist_from_edge < 8.0) {
		vec2 L = normalize(vec2(-0.7071, -0.7071));
		float facing = dot(normal, L);
		float p_hi = facing > 0.0 ? pow(facing, 3.2) : 0.0;
		float p_lo = facing < 0.0 ? pow(-facing, 3.4) : 0.0;
		float spec_d = p_hi + 0.58 * p_lo;
		float hair = exp(-dist_from_edge / 0.85);
		float glow = exp(-dist_from_edge / 3.0) * 0.14 * spec_d;
		float rim_aa = (sdf_r > 0.5 && !ssd_joined)
			? (1.0 - smoothstep(-0.75, 0.25, sd))
			: 1.0;
		float edge_hi = (hair * (0.16 + 0.95 * spec_d) + glow) * specular * dyn_k * rim_aa;
		vec3 rim_col = mix(vec3(0.98, 0.99, 1.0),
			clamp(color * 1.45 + 0.55, 0.0, 1.0), dyn_k * 0.55);
		color += edge_hi * rim_col;
	}

	/* [tahoe-glass] meniscus: subtle monotonic rim caustic (no inner-frame ring seam) */
	if (sd <= 0.0 && meniscus > 0.001 && dist_from_edge < 10.0) {
		vec2 Lm = normalize(vec2(-0.7071, -0.7071));
		float fm = dot(normal, Lm);
		float sm = (fm > 0.0 ? pow(fm, 2.4) : 0.0) + 0.45 * (fm < 0.0 ? pow(-fm, 2.6) : 0.0);
		float men = exp(-dist_from_edge / 4.0) * sm;
		vec3 men_col = mix(vec3(0.96, 0.98, 1.0), clamp(color * 1.3 + 0.35, 0.0, 1.0), dyn_k * 0.5);
		color += men * 0.055 * clamp(meniscus, 0.0, 1.0) * men_col;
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


	/* [snow-glass] frost crystals, top-edge snow cap, and subtle snow flecks on glass */
	if (snow_enabled > 0.5) {
		if (snow_intensity > 0.001) {
			float f1 = snowBlurFleckLayer(local, 54.0, 46.0, snow_time, 1.3, snow_intensity) * 0.34;
			float f2 = snowBlurFleckLayer(local, 92.0, 72.0, snow_time, 3.7, snow_intensity) * 0.42;
			float flecks = clamp(f1 + f2, 0.0, 0.55);
			color = mix(color, vec3(0.95, 0.98, 1.0), flecks);
		}
		if (snow_frost > 0.001) {
			float fm = snowFrostMask(local, src_size, snow_frost);
			if (fm > 0.001) {
				float sparkle = step(0.965, snowHash12(floor(local * 0.65))) * fm * 0.35;
				vec3 frost_col = vec3(0.86, 0.93, 1.0);
				color = mix(color, frost_col, fm * 0.44);
				color = clamp(color + vec3(sparkle), 0.0, 1.0);
			}
		}
		if (snow_cap > 0.5 && snow_cap_height > 0.5 && local.y < snow_cap_height + 6.0) {
			float drift_h = snowDriftProfile(local.x, src_size.x, snow_cap_height);
			if (drift_h > 0.5) {
				float cap_m = 1.0 - smoothstep(drift_h - 1.4, drift_h + 0.8, local.y);
				float under_shadow = smoothstep(drift_h - 1.0, drift_h + 1.0, local.y)
					* (1.0 - smoothstep(drift_h + 1.0, drift_h + 4.5, local.y));
				color *= (1.0 - under_shadow * 0.22);
				float shade = smoothstep(0.0, max(drift_h, 1.0), local.y);
				vec3 snow_col = mix(vec3(0.98, 0.99, 1.0), vec3(0.83, 0.89, 0.96), shade * 0.45);
				color = mix(color, snow_col, cap_m * 0.94);
			}
		}
	}

	// Straight tint, its alpha scales the blending amount.
	if (!tahoe_mode && tint_strength > 0.001 && tint.a > 0.001) {
		float eff_tint = tint_strength * tint.a;
		/* [tahoe-glass] adapt tint strength to backdrop luminance */
		if (adaptive_tint > 0.001) {
			float l = dot(color, vec3(0.2126, 0.7152, 0.0722));
			float tint_l = dot(tint.rgb, vec3(0.2126, 0.7152, 0.0722));
			float is_dark = tint_l < 0.5 ? 1.0 : 0.0;
			float lw = smoothstep(0.20, 0.80, l);
			float adapt = mix(is_dark > 0.5 ? 0.50 : 0.35,
				is_dark > 0.5 ? 1.25 : 1.05, lw);
			eff_tint *= mix(1.0, adapt, clamp(adaptive_tint, 0.0, 1.0));
		}
		color = mix(color, tint.rgb, clamp(eff_tint, 0.0, 1.0));
	}

	color = clamp(color, 0.0, 1.0);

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
