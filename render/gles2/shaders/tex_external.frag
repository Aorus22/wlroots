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


/* [snow-glass-tex] 3-layer parallax outdoor falling snow on wallpaper + window top snow cap & corner frost */
uniform float u_snow_bg_enabled;
uniform vec2 u_snow_bg_size;
uniform vec4 u_snow_bg_src;
uniform float u_snow_bg_time;
uniform float u_snow_bg_intensity;
uniform float u_snow_bg_speed;
uniform float u_snow_bg_size_px;
uniform float u_snow_bg_wind;

uniform float u_snow_win_enabled;
uniform vec2 u_snow_win_size;
uniform vec4 u_snow_win_src;
uniform vec4 u_snow_win_geom;
uniform float u_snow_win_seed;
uniform float u_snow_win_frost;
uniform float u_snow_win_cap;
uniform float u_snow_win_cap_h;

float snowTexHash11(float p) {
	p = fract(p * 0.1031);
	p *= p + 33.33;
	p *= p + p;
	return fract(p);
}

float snowTexHash12(vec2 p) {
	vec3 p3 = fract(vec3(p.xyx) * 0.1031);
	p3 += dot(p3, p3.yzx + 33.33);
	return fract((p3.x + p3.y) * p3.z);
}

float snowTexNoise1D(float x) {
	float i = floor(x);
	float f = fract(x);
	float u = f * f * (3.0 - 2.0 * f);
	return mix(snowTexHash11(i), snowTexHash11(i + 1.0), u);
}

float snowTexNoise2D(vec2 p) {
	vec2 i = floor(p);
	vec2 f = fract(p);
	vec2 u = f * f * (3.0 - 2.0 * f);
	float a = snowTexHash12(i);
	float b = snowTexHash12(i + vec2(1.0, 0.0));
	float c = snowTexHash12(i + vec2(0.0, 1.0));
	float d = snowTexHash12(i + vec2(1.0, 1.0));
	return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

float snowFlakeLayer(vec2 px, float cell, float fall_speed, float flake_r,
		float sway_amp, float t, float seed, float intensity) {
	float sway = sin(px.y * 0.011 + t * 1.15 + seed * 4.3) * sway_amp;
	vec2 p = vec2(px.x - px.y * u_snow_bg_wind + sway, px.y - t * fall_speed);
	vec2 gv = p / cell;
	vec2 id = floor(gv);
	float col_rnd = snowTexHash12(vec2(id.x, seed));
	gv.y += col_rnd * 2.9;
	id = floor(gv);
	vec2 st = fract(gv) - 0.5;

	float n = snowTexHash12(id + vec2(seed * 19.7, seed * 7.3));
	if (n > intensity) {
		return 0.0;
	}
	vec2 off = (vec2(fract(n * 37.1), fract(n * 83.9)) - 0.5) * 0.56;
	vec2 d = (st - off) * cell;
	float r = flake_r * mix(0.65, 1.30, fract(n * 53.3));
	float dist2 = dot(d, d);
	if (dist2 >= r * r) {
		return 0.0;
	}
	float dist = sqrt(dist2);
	float core = 1.0 - smoothstep(r * 0.25, r, dist);
	float alpha_var = mix(0.42, 1.0, fract(n * 97.1));
	return core * alpha_var;
}

vec4 apply_snow_tex_effect(vec4 color, vec2 uv) {
	if (u_snow_bg_enabled > 0.5 && u_snow_bg_intensity > 0.001) {
		vec2 norm_uv = (uv - u_snow_bg_src.xy) / max(u_snow_bg_src.zw, vec2(0.0001));
		vec2 px = norm_uv * u_snow_bg_size;
		float t = u_snow_bg_time * max(u_snow_bg_speed, 0.0);
		float sint = clamp(u_snow_bg_intensity, 0.0, 1.0);
		float fsize = max(u_snow_bg_size_px, 2.0);

		float far_s  = snowFlakeLayer(px, 38.0,  42.0, fsize * 0.28,  7.0, t, 1.3, sint * 0.85) * 0.38;
		float mid_s  = snowFlakeLayer(px, 68.0,  78.0, fsize * 0.48, 13.0, t, 3.1, sint * 0.72) * 0.62;
		float near_s = snowFlakeLayer(px, 118.0, 128.0, fsize * 0.78, 19.0, t, 6.7, sint * 0.52) * 0.88;

		float snow = clamp(far_s + mid_s + near_s, 0.0, 0.92);
		float haze = smoothstep(0.62, 1.0, norm_uv.y) * 0.06 * sint;
		vec3 rgb = color.rgb;
		rgb = mix(rgb, vec3(0.76, 0.84, 0.94), haze);
		rgb = mix(rgb, vec3(0.96, 0.98, 1.0), snow);
		color = vec4(rgb, color.a);
	}

	if (u_snow_win_enabled > 0.5 && color.a > 0.02) {
		vec2 norm_uv = (uv - u_snow_win_src.xy) / max(u_snow_win_src.zw, vec2(0.0001));
		vec2 px = norm_uv * u_snow_win_size - u_snow_win_geom.xy;
		vec2 sz = u_snow_win_geom.zw;
		if (px.x >= -1.0 && px.x <= sz.x + 1.0 && px.y >= -1.0 && px.y <= sz.y + 1.0) {
			vec3 rgb = color.rgb / max(color.a, 0.001);
			bool changed = false;

			// Icy rime frost creeping in from window corners & outer rim
			if (u_snow_win_frost > 0.001 && sz.x >= 48.0 && sz.y >= 36.0) {
				float d_l = max(px.x, 0.0);
				float d_r = max(sz.x - px.x, 0.0);
				float d_t = max(px.y, 0.0);
				float d_b = max(sz.y - px.y, 0.0);
				float d_edge = min(min(d_l, d_r), min(d_t, d_b));
				float reach = mix(16.0, 58.0, u_snow_win_frost);
				if (d_edge < reach * 1.4) {
					vec2 corner_d = vec2(min(d_l, d_r), min(d_t, d_b));
					float corner_boost = 1.0 - smoothstep(0.0, reach * 1.55, length(corner_d));
					float edge_zone = 1.0 - smoothstep(0.0, reach * 0.45, d_edge);
					float zone = clamp(max(edge_zone * 0.55, corner_boost * 1.0), 0.0, 1.0);
					if (zone > 0.001) {
						float c1 = snowTexNoise2D(px * 0.085 + vec2(u_snow_win_seed));
						float c2 = snowTexNoise2D(px * 0.23 + vec2(c1 * 2.1, -c1 * 1.6));
						float crystal = smoothstep(0.30, 0.78, c1 * 0.55 + c2 * 0.45);
						float fm = clamp(zone * (0.42 + 0.58 * crystal) * u_snow_win_frost, 0.0, 0.78);
						float sparkle = step(0.97, snowTexHash12(floor(px * 0.7))) * fm * 0.30;
						rgb = mix(rgb, vec3(0.86, 0.93, 1.0), fm * 0.46);
						rgb = clamp(rgb + vec3(sparkle), 0.0, 1.0);
						changed = true;
					}
				}
			}

			// Organic bumpy snow cap piled along the top edge of the window
			if (u_snow_win_cap > 0.5 && u_snow_win_cap_h > 0.5 && px.y >= 0.0 && px.y < u_snow_win_cap_h + 6.0) {
				float edge_taper = smoothstep(0.0, min(20.0, sz.x * 0.14), px.x)
					* smoothstep(0.0, min(20.0, sz.x * 0.14), sz.x - px.x);
				float n1 = snowTexNoise1D(px.x * 0.022 + u_snow_win_seed);
				float n2 = snowTexNoise1D(px.x * 0.068 + u_snow_win_seed * 2.3 + 7.1) * 0.45;
				float n3 = snowTexNoise1D(px.x * 0.165 + u_snow_win_seed * 3.7 + 19.3) * 0.20;
				float mound = clamp((n1 + n2 + n3) / 1.42, 0.0, 1.0);
				float drift_h = u_snow_win_cap_h * (0.28 + 0.72 * mound) * edge_taper;
				if (drift_h > 0.5) {
					float cap_m = 1.0 - smoothstep(drift_h - 1.4, drift_h + 0.8, px.y);
					float under_sh = smoothstep(drift_h - 1.0, drift_h + 1.0, px.y)
						* (1.0 - smoothstep(drift_h + 1.0, drift_h + 4.5, px.y));
					rgb *= (1.0 - under_sh * 0.24);
					float shade = smoothstep(0.0, max(drift_h, 1.0), px.y);
					vec3 snow_col = mix(vec3(0.98, 0.99, 1.0), vec3(0.83, 0.89, 0.96), shade * 0.45);
					rgb = mix(rgb, snow_col, cap_m * 0.95);
					changed = true;
				}
			}

			if (changed) {
				color = vec4(rgb * color.a, color.a);
			}
		}
	}

	return color;
}

uniform float u_round_bottom_enabled;
uniform vec2 u_round_bottom_size;
uniform vec4 u_round_bottom_src;
uniform vec4 u_round_bottom_geom;
uniform float u_round_bottom_top_radius;
uniform float u_round_bottom_radius;

vec4 apply_round_bottom(vec4 color, vec2 uv) {
	if (u_round_bottom_enabled < 0.5 ||
			(u_round_bottom_top_radius <= 0.5 && u_round_bottom_radius <= 0.5)) {
		return color;
	}
	vec2 norm_uv = (uv - u_round_bottom_src.xy) / max(u_round_bottom_src.zw, vec2(0.0001));
	vec2 px = norm_uv * u_round_bottom_size - u_round_bottom_geom.xy;
	vec2 sz = u_round_bottom_geom.zw;
	float rt = min(u_round_bottom_top_radius, min(sz.x * 0.5, sz.y * 0.5));
	float rb = min(u_round_bottom_radius, min(sz.x * 0.5, sz.y * 0.5));
	if (rt > 0.5 && px.y < rt) {
		float dy = rt - px.y;
		if (px.x < rt) {
			float d = length(vec2(rt - px.x, dy)) - rt;
			color *= (1.0 - smoothstep(-0.75, 0.75, d));
		} else if (px.x > sz.x - rt) {
			float d = length(vec2(px.x - (sz.x - rt), dy)) - rt;
			color *= (1.0 - smoothstep(-0.75, 0.75, d));
		}
	}
	if (rb > 0.5 && px.y > sz.y - rb) {
		float dy = px.y - (sz.y - rb);
		if (px.x < rb) {
			float d = length(vec2(rb - px.x, dy)) - rb;
			color *= (1.0 - smoothstep(-0.75, 0.75, d));
		} else if (px.x > sz.x - rb) {
			float d = length(vec2(px.x - (sz.x - rb), dy)) - rb;
			color *= (1.0 - smoothstep(-0.75, 0.75, d));
		}
	}
	return color;
}

void main() {
	vec4 c = texture2D(texture0, v_texcoord) * alpha;
	gl_FragColor = apply_round_bottom(apply_snow_tex_effect(apply_rain_bg_effect(apply_paper_effect(c, v_texcoord), v_texcoord), v_texcoord), v_texcoord);
}
