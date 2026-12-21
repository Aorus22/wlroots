/*
 * Dual-Kawase downsampling filter.
 *
 * Adapted from SceneFX (MIT license), render/fx_renderer/shaders/blur1.frag.
 * Unlike SceneFX, each blur level is stored in its own texture sized to that
 * level, so sampling uses plain 0..1 UVs.
 */
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

varying vec2 v_texcoord;
uniform sampler2D tex;
uniform vec2 halfpixel;
uniform float radius;

void main() {
	vec2 uv = v_texcoord;
	vec2 off = halfpixel * max(radius, 1.0);

	vec4 sum = texture2D(tex, uv) * 4.0;
	sum += texture2D(tex, uv - off);
	sum += texture2D(tex, uv + off);
	sum += texture2D(tex, uv + vec2(off.x, -off.y));
	sum += texture2D(tex, uv - vec2(off.x, -off.y));

	gl_FragColor = sum / 8.0;
}
