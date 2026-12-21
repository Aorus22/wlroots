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

void main() {
	vec4 c = texture2D(texture0, v_texcoord) * alpha;
	gl_FragColor = apply_paper_effect(c, v_texcoord);
}
