#extension GL_OES_EGL_image_external : require

#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

varying vec2 v_texcoord;
uniform samplerExternalOES texture0;
uniform float alpha;

uniform float u_paper_enabled;
uniform vec2 u_paper_size;
uniform vec4 u_paper_src;
uniform vec4 u_paper_geom;
uniform float u_paper_seed;
uniform float u_paper_roughness;
uniform float u_paper_grain;
uniform float u_paper_tape;

float paper_hash1(float n) {
	return fract(sin(n * 127.1 + u_paper_seed * 311.7) * 43758.5453123);
}

float paper_hash2(vec2 p) {
	return fract(sin(dot(p, vec2(127.1, 311.7)) + u_paper_seed * 19.19) * 43758.5453123);
}

float paper_noise1d(float x, float channel) {
	float i = floor(x);
	float f = fract(x);
	float u = f * f * (3.0 - 2.0 * f);
	float a = paper_hash1(i + channel * 97.3);
	float b = paper_hash1(i + 1.0 + channel * 97.3);
	return mix(a, b, u);
}

float paper_tear(float coord_px, float channel) {
	float n1 = paper_noise1d(coord_px * 0.045, channel) - 0.5;
	float n2 = (paper_noise1d(coord_px * 0.14, channel + 11.0) - 0.5) * 0.52;
	float n3 = (paper_noise1d(coord_px * 0.34, channel + 29.0) - 0.5) * 0.24;
	return (n1 + n2 + n3) * u_paper_roughness * 1.65;
}

vec4 apply_paper_effect(vec4 color, vec2 uv) {
	if (u_paper_enabled < 0.5) {
		return color;
	}
	vec2 norm_uv = (uv - u_paper_src.xy) / max(u_paper_src.zw, vec2(0.0001));
	vec2 px = norm_uv * u_paper_size - u_paper_geom.xy;
	vec2 sz = u_paper_geom.zw;
	float margin = max(2.5, u_paper_roughness * 0.95);
	float d_left   = px.x - (margin + paper_tear(px.y, 1.0));
	float d_right  = (sz.x - px.x) - (margin + paper_tear(px.y, 2.0));
	float d_top    = px.y - (margin + paper_tear(px.x, 3.0));
	float d_bottom = (sz.y - px.y) - (margin + paper_tear(px.x, 4.0));
	float edge_dist = min(min(d_left, d_right), min(d_top, d_bottom));

	// Pure transparent outside torn edge (no rectangular box halo around SSD/CSD bounds)
	if (edge_dist < -0.85) {
		return vec4(0.0);
	}

	float edge_mask = smoothstep(-0.85, 0.85, edge_dist);
	if (edge_mask <= 0.001) {
		return vec4(0.0);
	}
	vec3 rgb = color.rgb;
	if (u_paper_grain > 0.001) {
		float luma = dot(rgb, vec3(0.299, 0.587, 0.114));
		float weight = smoothstep(0.18, 0.78, luma);
		float fine = paper_hash2(floor(px)) - 0.5;
		float fiber = paper_hash2(floor(vec2(px.x * 0.25, px.y))) - 0.5;
		float grain = (fine * 0.6 + fiber * 0.4) * u_paper_grain * (0.35 + 0.65 * weight);
		rgb = clamp(rgb + vec3(grain, grain * 0.96, grain * 0.88), 0.0, 1.0);
	}
	// Warm deckled paper edge rim (2.2px)
	float rim = (1.0 - smoothstep(0.0, 2.4, edge_dist)) * edge_mask;
	rgb = mix(rgb, vec3(0.74, 0.68, 0.57), rim * 0.65);

	// Optional subtle washi masking tape near top-right corner of visible window
	if (u_paper_tape > 0.5) {
		vec2 tc = px - vec2(sz.x - 44.0, 14.0);
		float ca = 0.961;
		float sa = 0.276;
		vec2 rot = vec2(tc.x * ca - tc.y * sa, tc.x * sa + tc.y * ca);
		if (abs(rot.x) < 32.0 && abs(rot.y) < 8.5) {
			rgb = mix(rgb, vec3(0.87, 0.82, 0.69), 0.56);
		}
	}
	return vec4(rgb * edge_mask, color.a * edge_mask);
}


/* [rain-glass-bg] 3-layer parallax falling outdoor rain on wallpaper layer */
uniform float u_rain_bg_enabled;
uniform vec2 u_rain_bg_size;
uniform vec4 u_rain_bg_src;
uniform float u_rain_bg_time;
uniform float u_rain_bg_intensity;
uniform float u_rain_bg_speed;
uniform float u_rain_bg_wind;

float rainBgHash(vec2 p) {
	vec3 p3 = fract(vec3(p.xyx) * 0.1031);
	p3 += dot(p3, p3.yzx + 33.33);
	return fract((p3.x + p3.y) * p3.z);
}

float rainStreakLayer(vec2 px, float cell_w, float cell_h, float fall_speed,
		float streak_w, float t, float seed, float intensity) {
	vec2 p = vec2(px.x - px.y * u_rain_bg_wind, px.y - t * fall_speed);
	vec2 gv = vec2(p.x / cell_w, p.y / cell_h);
	vec2 id = floor(gv);
	float col_rnd = rainBgHash(vec2(id.x, seed));
	gv.y += col_rnd * 3.7;
	id = floor(gv);
	vec2 st = fract(gv);

	float n = rainBgHash(id + vec2(seed * 13.7, seed * 5.3));
	if (n > intensity) {
		return 0.0;
	}

	float rx = 0.15 + 0.70 * fract(n * 41.3);
	float dx = abs(st.x - rx) * cell_w;
	if (dx >= streak_w) {
		return 0.0;
	}
	float line_x = 1.0 - smoothstep(streak_w * 0.35, streak_w, dx);

	// Motion-blurred falling streak: brighter at leading bottom tip, fades upward
	float len = mix(0.28, 0.72, fract(n * 19.7));
	float head = 0.25 + 0.65 * fract(n * 73.1);
	float d_y = head - st.y;
	float line_y = smoothstep(0.0, 0.03, d_y) * (1.0 - smoothstep(0.03, len, d_y));

	float alpha_var = mix(0.45, 1.0, fract(n * 97.1));
	return line_x * line_y * alpha_var;
}

vec4 apply_rain_bg_effect(vec4 color, vec2 uv) {
	if (u_rain_bg_enabled < 0.5 || u_rain_bg_intensity < 0.001) {
		return color;
	}
	vec2 norm_uv = (uv - u_rain_bg_src.xy) / max(u_rain_bg_src.zw, vec2(0.0001));
	vec2 px = norm_uv * u_rain_bg_size;
	float t = u_rain_bg_time * max(u_rain_bg_speed, 0.0);
	float rint = clamp(u_rain_bg_intensity, 0.0, 1.0);

	// 3 parallax depth layers: far mist rain, mid rain, near crisp streaks
	float far_r  = rainStreakLayer(px, 24.0,  95.0,  620.0, 0.95, t, 1.1, rint * 0.85) * 0.14;
	float mid_r  = rainStreakLayer(px, 44.0, 165.0,  980.0, 1.25, t, 2.7, rint * 0.78) * 0.25;
	float near_r = rainStreakLayer(px, 82.0, 270.0, 1450.0, 1.65, t, 5.3, rint * 0.62) * 0.38;

	float rain = clamp(far_r + mid_r + near_r, 0.0, 0.72);
	// Subtle cool overcast haze near the bottom for depth
	float mist = smoothstep(0.55, 1.0, norm_uv.y) * 0.07 * rint;

	vec3 rgb = color.rgb;
	vec3 rain_col = vec3(0.84, 0.90, 0.97);
	rgb = mix(rgb, vec3(0.62, 0.69, 0.78), mist);
	rgb = mix(rgb, rain_col, rain);
	return vec4(rgb, color.a);
}

void main() {
	vec4 c = texture2D(texture0, v_texcoord) * alpha;
	gl_FragColor = apply_rain_bg_effect(apply_paper_effect(c, v_texcoord), v_texcoord);
}
