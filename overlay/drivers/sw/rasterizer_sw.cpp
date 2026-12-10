#include "rasterizer_sw.h"
#include "sw_screen_effects.h"

#include "core/local_vector.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "core/version.h"
#include "core/print_string.h"
#include "servers/visual_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Pixels are 32-bit words holding the bytes R, G, B, A in memory order (little endian: 0xAABBGGRR). */
#define PX_R(p) ((p) & 255)
#define PX_G(p) (((p) >> 8) & 255)
#define PX_B(p) (((p) >> 16) & 255)
#define PX_A(p) ((p) >> 24)
#define PX_MAKE(r, g, b, a) ((uint32_t)(r) | ((uint32_t)(g) << 8) | ((uint32_t)(b) << 16) | ((uint32_t)(a) << 24))

/* The memory of the SF3500 answers in about 300 ns and the processor has a 32 KB first-level cache and no second level (measured by
 * the FroggyVC port), so data that is not asked for early is waited for. A read prefetch (pref 0) works; a store prefetch does
 * not; "pref 30" (prepare for store) takes a 32-byte line without reading it, which makes whole-line writes about four times faster
 * but is only allowed for a line that is then written completely. */
#define SW_PFR(p) __builtin_prefetch((p), 0, 3)
#if defined(__mips__)
#define SW_PREP(p) __asm__ volatile("pref 30, 0(%0)" ::"r"(p) : "memory")
#else
/* host test: PT_SIMPREP=1 wipes the line the way the device may (its content is undefined after pref 30), so a line that is
 * not written completely shows up as black pixels */
static _FORCE_INLINE_ void _sim_prep(const void *p) {
	static const bool on = getenv("PT_SIMPREP") != NULL;
	if (on) memset((void *)((uintptr_t)p & ~(uintptr_t)31), 0, 32);
}
#define SW_PREP(p) _sim_prep(p)
#endif

/* n pixels of one colour; whole aligned lines inside the span are prepared for store */
static _FORCE_INLINE_ void _row_fill(uint32_t *p, uint32_t *end, uint32_t px) {
	while (p < end && ((uintptr_t)p & 31)) *p++ = px;
	for (; p + 8 <= end; p += 8) {
		if (p + 40 <= end) SW_PREP(p + 32);
		p[0] = px;
		p[1] = px;
		p[2] = px;
		p[3] = px;
		p[4] = px;
		p[5] = px;
		p[6] = px;
		p[7] = px;
	}
	while (p < end) *p++ = px;
}

/* n pixels copied (every pixel of the destination is overwritten) */
static _FORCE_INLINE_ void _row_copy(uint32_t *d, const uint32_t *s, int n) {
	uint32_t *end = d + n;
	while (d < end && ((uintptr_t)d & 31)) *d++ = *s++;
	for (; d + 8 <= end; d += 8, s += 8) {
		if (d + 40 <= end) SW_PREP(d + 32);
		SW_PFR(s + 24);
		uint32_t a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3], a4 = s[4], a5 = s[5], a6 = s[6], a7 = s[7];
		d[0] = a0;
		d[1] = a1;
		d[2] = a2;
		d[3] = a3;
		d[4] = a4;
		d[5] = a5;
		d[6] = a6;
		d[7] = a7;
	}
	while (d < end) *d++ = *s++;
}

/* n pixels taken from a texture row through a column table (every pixel of the destination is overwritten) */
static _FORCE_INLINE_ void _row_gather(uint32_t *d, const uint32_t *srow, const int *xs, int n) {
	uint32_t *end = d + n;
	while (d < end && ((uintptr_t)d & 31)) *d++ = srow[*xs++];
	for (; d + 8 <= end; d += 8, xs += 8) {
		if (d + 40 <= end) {
			SW_PREP(d + 32);
			SW_PFR(srow + xs[24]);
		}
		uint32_t a0 = srow[xs[0]], a1 = srow[xs[1]], a2 = srow[xs[2]], a3 = srow[xs[3]], a4 = srow[xs[4]], a5 = srow[xs[5]], a6 = srow[xs[6]], a7 = srow[xs[7]];
		d[0] = a0;
		d[1] = a1;
		d[2] = a2;
		d[3] = a3;
		d[4] = a4;
		d[5] = a5;
		d[6] = a6;
		d[7] = a7;
	}
	while (d < end) *d++ = srow[*xs++];
}

/* ------------------------------------------------------------------ */
/* textures and render targets                                          */
/* ------------------------------------------------------------------ */

struct SWTexture : public RID_Data {
	int width, height;
	uint32_t flags;
	Image::Format format;
	Ref<Image> image; // as given (may be any format)
	String path;
	uint32_t *px; // RGBA8 copy, built on first use
	bool opaque; // every pixel of px has alpha 255 (known once px is built)
	uint8_t *row_kind; // per texel row of px: 2 = every pixel alpha 255, 0 = every pixel alpha 0, 1 = mixed
	bool dirty;
	SWRenderTarget *rt; // set when this texture is the colour of a render target
	uint32_t stamp; // new value every time the contents change (what is drawn with it must then be redrawn)

	SWTexture() {
		stamp = 0;
		width = height = 0;
		flags = 0;
		format = Image::FORMAT_RGBA8;
		px = NULL;
		opaque = false;
		row_kind = NULL;
		dirty = true;
		rt = NULL;
	}
	~SWTexture() {
		if (px) memfree(px);
		if (row_kind) memfree(row_kind);
	}
};

struct SWRenderTarget : public RID_Data {
	int x, y, width, height;
	uint32_t *pix;
	bool transparent;
	bool used;
	RID texture;
	SWTexture *tex;

	SWRenderTarget() {
		x = y = 0;
		width = height = 0;
		pix = NULL;
		transparent = false;
		used = false;
		tex = NULL;
	}
	~SWRenderTarget() {
		if (pix) memfree(pix);
	}
};

static uint32_t g_tex_stamp = 0;
static uint64_t g_perf_tex_us = 0;
static uint32_t g_perf_tex_n = 0;

static void _tex_scan_opaque(SWTexture *t, size_t n) {
	if (t->row_kind) {
		memfree(t->row_kind);
		t->row_kind = NULL;
	}
	t->opaque = false;
	if (t->width <= 0 || t->height <= 0) return;
	t->row_kind = (uint8_t *)memalloc(t->height);
	bool all = true;
	for (int y = 0; y < t->height; y++) {
		const uint32_t *p = t->px + (size_t)y * t->width;
		uint32_t a_and = 0xff000000u, a_or = 0;
		for (int x = 0; x < t->width; x++) {
			a_and &= p[x];
			a_or |= p[x];
		}
		uint8_t k = (a_and >> 24) == 255 ? 2 : ((a_or >> 24) == 0 ? 0 : 1);
		t->row_kind[y] = k;
		if (k != 2) all = false;
	}
	t->opaque = all;
}

static void _tex_update(SWTexture *t) {
	if (!t->dirty) return;
	uint64_t _t0 = OS::get_singleton()->get_ticks_usec();
	t->dirty = false;
	t->opaque = false;
	if (t->row_kind) {
		memfree(t->row_kind);
		t->row_kind = NULL;
	}
	if (t->px) {
		memfree(t->px);
		t->px = NULL;
	}
	if (t->image.is_null() || t->width <= 0 || t->height <= 0) return;
	Ref<Image> img = t->image;
	size_t n = (size_t)t->width * t->height;
	Image::Format fmt = img->get_format();

	// Fast direct conversions for the formats the 2D engine produces (imported textures: RGBA8/RGB8, font atlases: LA8/L8).
	// Image::convert() goes through a float colour per pixel, which is far too slow on this CPU for a glyph atlas that is
	// re-sent every time a new character appears. Level 0 always comes first in the data, mipmaps are simply ignored.
	if (fmt == Image::FORMAT_RGBA8 || fmt == Image::FORMAT_RGB8 || fmt == Image::FORMAT_LA8 || fmt == Image::FORMAT_L8 || fmt == Image::FORMAT_R8) {
		PoolVector<uint8_t> data = img->get_data();
		PoolVector<uint8_t>::Read r = data.read();
		const uint8_t *src = r.ptr();
		size_t need = fmt == Image::FORMAT_RGBA8 ? n * 4 : (fmt == Image::FORMAT_RGB8 ? n * 3 : (fmt == Image::FORMAT_LA8 ? n * 2 : n));
		t->px = (uint32_t *)memalloc(n * 4);
		if ((size_t)data.size() >= need) {
			uint32_t *dst = t->px;
			switch (fmt) {
				case Image::FORMAT_RGBA8:
					memcpy(dst, src, n * 4);
					break;
				case Image::FORMAT_RGB8:
					for (size_t i = 0; i < n; i++, src += 3) dst[i] = PX_MAKE(src[0], src[1], src[2], 255);
					break;
				case Image::FORMAT_LA8:
					for (size_t i = 0; i < n; i++, src += 2) dst[i] = PX_MAKE(src[0], src[0], src[0], src[1]);
					break;
				case Image::FORMAT_L8:
					for (size_t i = 0; i < n; i++) dst[i] = PX_MAKE(src[i], src[i], src[i], 255);
					break;
				default: // R8
					for (size_t i = 0; i < n; i++) dst[i] = PX_MAKE(src[i], 0, 0, 255);
					break;
			}
		} else {
			memset(t->px, 0, n * 4);
		}
		_tex_scan_opaque(t, n);
		g_perf_tex_us += OS::get_singleton()->get_ticks_usec() - _t0;
		g_perf_tex_n++;
		return;
	}

	// anything else (compressed formats, float formats ...): the general route
	img = t->image->duplicate();
	if (img->is_compressed()) img->decompress();
	if (img->has_mipmaps()) img->clear_mipmaps();
	img->convert(Image::FORMAT_RGBA8);
	t->px = (uint32_t *)memalloc(n * 4);
	PoolVector<uint8_t> data = img->get_data();
	PoolVector<uint8_t>::Read r = data.read();
	if ((size_t)data.size() >= n * 4) {
		memcpy(t->px, r.ptr(), n * 4);
	} else {
		memset(t->px, 0, n * 4);
	}
	_tex_scan_opaque(t, n);
	g_perf_tex_us += OS::get_singleton()->get_ticks_usec() - _t0;
	g_perf_tex_n++;
}

static _FORCE_INLINE_ uint32_t *_tex_pixels(SWTexture *t, int &w, int &h) {
	if (t->rt) {
		w = t->rt->width;
		h = t->rt->height;
		return t->rt->pix;
	}
	_tex_update(t);
	w = t->width;
	h = t->height;
	return t->px;
}

RasterizerStorageSW::RasterizerStorageSW() {
	RasterizerStorage::base_singleton = this;
}

RasterizerStorageSW::~RasterizerStorageSW() {
}

RID RasterizerStorageSW::texture_create() {
	SWTexture *t = memnew(SWTexture);
	return sw_texture_owner.make_rid(t);
}

void RasterizerStorageSW::texture_allocate(RID p_texture, int p_width, int p_height, int p_depth_3d, Image::Format p_format, VisualServer::TextureType p_type, uint32_t p_flags) {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!t);
	t->width = p_width;
	t->height = p_height;
	t->flags = p_flags;
	t->format = p_format;
	t->image = Ref<Image>(memnew(Image));
	t->image->create(p_width, p_height, false, p_format);
	t->dirty = true;
	t->stamp = ++g_tex_stamp;
}

void RasterizerStorageSW::texture_set_data(RID p_texture, const Ref<Image> &p_image, int p_level) {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!t);
	ERR_FAIL_COND(p_image.is_null());
	t->width = p_image->get_width();
	t->height = p_image->get_height();
	t->format = p_image->get_format();
	t->image = p_image; // no copy: the image is only read, and again whenever it is set again
	t->dirty = true;
	t->stamp = ++g_tex_stamp;
}

void RasterizerStorageSW::texture_set_data_partial(RID p_texture, const Ref<Image> &p_image, int src_x, int src_y, int src_w, int src_h, int dst_x, int dst_y, int p_dst_mip, int p_level) {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!t);
	ERR_FAIL_COND(p_image.is_null());
	ERR_FAIL_COND(t->image.is_null());
	ERR_FAIL_COND(t->format != p_image->get_format());
	t->image->blit_rect(p_image, Rect2(src_x, src_y, src_w, src_h), Vector2(dst_x, dst_y));
	t->dirty = true;
	t->stamp = ++g_tex_stamp;
}

Ref<Image> RasterizerStorageSW::texture_get_data(RID p_texture, int p_level) const {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!t, Ref<Image>());
	return t->image;
}

void RasterizerStorageSW::texture_set_flags(RID p_texture, uint32_t p_flags) {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!t);
	t->flags = p_flags;
}

uint32_t RasterizerStorageSW::texture_get_flags(RID p_texture) const {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!t, 0);
	return t->flags;
}

Image::Format RasterizerStorageSW::texture_get_format(RID p_texture) const {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!t, Image::FORMAT_RGB8);
	return t->format;
}

uint32_t RasterizerStorageSW::texture_get_width(RID p_texture) const {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!t, 0);
	return t->rt ? t->rt->width : t->width;
}

uint32_t RasterizerStorageSW::texture_get_height(RID p_texture) const {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!t, 0);
	return t->rt ? t->rt->height : t->height;
}

void RasterizerStorageSW::texture_set_path(RID p_texture, const String &p_path) {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!t);
	t->path = p_path;
}

String RasterizerStorageSW::texture_get_path(RID p_texture) const {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!t, String());
	return t->path;
}

void RasterizerStorageSW::texture_set_size_override(RID p_texture, int p_width, int p_height, int p_depth_3d) {
}

Size2 RasterizerStorageSW::texture_size_with_proxy(RID p_texture) const {
	return Size2(texture_get_width(p_texture), texture_get_height(p_texture));
}

/* ---------------- shaders / materials (not run, only classified) ---------------- */

RID RasterizerStorageSW::shader_create() {
	SWShader *s = memnew(SWShader);
	return sw_shader_owner.make_rid(s);
}

void RasterizerStorageSW::shader_set_code(RID p_shader, const String &p_code) {
	SWShader *s = sw_shader_owner.getornull(p_shader);
	ERR_FAIL_COND(!s);
	s->code = p_code;
	s->kind = 0;
	if (p_code.find("light_only") >= 0) s->kind |= SW_SHADER_LIGHT_ONLY;
	if (p_code.find("SCREEN_TEXTURE") >= 0) s->kind |= SW_SHADER_READS_SCREEN;
}

String RasterizerStorageSW::shader_get_code(RID p_shader) const {
	SWShader *s = sw_shader_owner.getornull(p_shader);
	ERR_FAIL_COND_V(!s, String());
	return s->code;
}

RID RasterizerStorageSW::material_create() {
	SWMaterial *m = memnew(SWMaterial);
	return sw_material_owner.make_rid(m);
}

void RasterizerStorageSW::material_set_shader(RID p_material, RID p_shader) {
	SWMaterial *m = sw_material_owner.getornull(p_material);
	ERR_FAIL_COND(!m);
	m->shader = p_shader;
}

RID RasterizerStorageSW::material_get_shader(RID p_material) const {
	SWMaterial *m = sw_material_owner.getornull(p_material);
	ERR_FAIL_COND_V(!m, RID());
	return m->shader;
}

void RasterizerStorageSW::material_set_param(RID p_material, const StringName &p_param, const Variant &p_value) {
	SWMaterial *m = sw_material_owner.getornull(p_material);
	ERR_FAIL_COND(!m);
	if (p_value.get_type() == Variant::NIL) {
		m->params.erase(p_param);
	} else {
		m->params[p_param] = p_value;
	}
}

Variant RasterizerStorageSW::material_get_param(RID p_material, const StringName &p_param) const {
	SWMaterial *m = sw_material_owner.getornull(p_material);
	ERR_FAIL_COND_V(!m, Variant());
	const Map<StringName, Variant>::Element *E = m->params.find(p_param);
	return E ? E->get() : Variant();
}

int RasterizerStorageSW::material_kind(RID p_material) const {
	if (!p_material.is_valid()) return 0;
	SWMaterial *m = sw_material_owner.getornull(p_material);
	if (!m || !m->shader.is_valid()) return 0;
	SWShader *s = sw_shader_owner.getornull(m->shader);
	return s ? s->kind : 0;
}

/* ---------------- meshes (2D) ---------------- */

RID RasterizerStorageSW::mesh_create() {
	SWMesh *m = memnew(SWMesh);
	return sw_mesh_owner.make_rid(m);
}

void RasterizerStorageSW::mesh_add_surface(RID p_mesh, uint32_t p_format, VS::PrimitiveType p_primitive, const PoolVector<uint8_t> &p_array, int p_vertex_count, const PoolVector<uint8_t> &p_index_array, int p_index_count, const AABB &p_aabb, const Vector<PoolVector<uint8_t> > &p_blend_shapes, const Vector<AABB> &p_bone_aabbs) {
	SWMesh *m = sw_mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!m);
	if (p_primitive != VS::PRIMITIVE_TRIANGLES || !(p_format & VS::ARRAY_FLAG_USE_2D_VERTICES)) {
		return; // only 2D triangle surfaces are drawn
	}

	uint32_t offsets[VS::ARRAY_MAX];
#if VERSION_MAJOR == 3 && VERSION_MINOR >= 5
	// 3.5 can keep the positions in a separate block before the other attributes (split stream): every array has its own stride
	uint32_t strides[VS::ARRAY_MAX];
	VisualServer::get_singleton()->mesh_surface_make_offsets_from_format(p_format, p_vertex_count, p_index_count, offsets, strides);
#define SW_STRIDE(a) strides[a]
#else
	uint32_t stride = VisualServer::get_singleton()->mesh_surface_make_offsets_from_format(p_format, p_vertex_count, p_index_count, offsets);
#define SW_STRIDE(a) stride
#endif

	SWMeshSurface s;
	s.vertex_count = p_vertex_count;
	s.vertices.resize(p_vertex_count);
	s.uvs.resize(p_vertex_count);
	s.colors.resize(p_vertex_count);

	PoolVector<uint8_t>::Read r = p_array.read();
	const uint8_t *base = r.ptr();
	for (int i = 0; i < p_vertex_count; i++) {
		Vector2 pos;
		if (p_format & VS::ARRAY_COMPRESS_VERTEX) {
			const uint16_t *h = (const uint16_t *)(base + (size_t)i * SW_STRIDE(VS::ARRAY_VERTEX) + offsets[VS::ARRAY_VERTEX]);
			pos = Vector2(Math::half_to_float(h[0]), Math::half_to_float(h[1]));
		} else {
			float f[2];
			memcpy(f, base + (size_t)i * SW_STRIDE(VS::ARRAY_VERTEX) + offsets[VS::ARRAY_VERTEX], 8);
			pos = Vector2(f[0], f[1]);
		}
		s.vertices.write[i] = pos;

		Vector2 uv;
		if (p_format & VS::ARRAY_FORMAT_TEX_UV) {
			if (p_format & VS::ARRAY_COMPRESS_TEX_UV) {
				const uint16_t *h = (const uint16_t *)(base + (size_t)i * SW_STRIDE(VS::ARRAY_TEX_UV) + offsets[VS::ARRAY_TEX_UV]);
				uv = Vector2(Math::half_to_float(h[0]), Math::half_to_float(h[1]));
			} else {
				float f[2];
				memcpy(f, base + (size_t)i * SW_STRIDE(VS::ARRAY_TEX_UV) + offsets[VS::ARRAY_TEX_UV], 8);
				uv = Vector2(f[0], f[1]);
			}
		}
		s.uvs.write[i] = uv;

		Color c(1, 1, 1, 1);
		if (p_format & VS::ARRAY_FORMAT_COLOR) {
			if (p_format & VS::ARRAY_COMPRESS_COLOR) {
				const uint8_t *b = base + (size_t)i * SW_STRIDE(VS::ARRAY_COLOR) + offsets[VS::ARRAY_COLOR];
				c = Color(b[0] / 255.0, b[1] / 255.0, b[2] / 255.0, b[3] / 255.0);
			} else {
				float f[4];
				memcpy(f, base + (size_t)i * SW_STRIDE(VS::ARRAY_COLOR) + offsets[VS::ARRAY_COLOR], 16);
				c = Color(f[0], f[1], f[2], f[3]);
			}
		}
		s.colors.write[i] = c;
	}

	if (p_format & VS::ARRAY_FORMAT_INDEX) {
		PoolVector<uint8_t>::Read ir = p_index_array.read();
		s.indices.resize(p_index_count);
		for (int i = 0; i < p_index_count; i++) {
			if (p_vertex_count >= (1 << 16)) {
				s.indices.write[i] = ((const uint32_t *)ir.ptr())[i];
			} else {
				s.indices.write[i] = ((const uint16_t *)ir.ptr())[i];
			}
		}
	} else {
		s.indices.resize(p_vertex_count);
		for (int i = 0; i < p_vertex_count; i++) s.indices.write[i] = i;
	}
	for (int i = 0; i < s.vertices.size(); i++) {
		if (i == 0 && m->surfaces.size() == 0) m->bounds = Rect2(s.vertices[0], Size2());
		else m->bounds.expand_to(s.vertices[i]);
	}
	m->surfaces.push_back(s);
}

void RasterizerStorageSW::mesh_clear(RID p_mesh) {
	SWMesh *m = sw_mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!m);
	m->surfaces.clear();
	m->bounds = Rect2();
}

RID RasterizerStorageSW::multimesh_create() {
	SWMultiMesh *mm = memnew(SWMultiMesh);
	mm->instances = 0;
	mm->visible = -1;
	mm->color_8bit = false;
	mm->has_color = false;
	mm->has_custom = false;
	mm->xform_format = VS::MULTIMESH_TRANSFORM_2D;
	return sw_multimesh_owner.make_rid(mm);
}

void RasterizerStorageSW::multimesh_allocate(RID p_multimesh, int p_instances, VS::MultimeshTransformFormat p_transform_format, VS::MultimeshColorFormat p_color_format, VS::MultimeshCustomDataFormat p_data) {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND(!mm);
	mm->instances = p_instances;
	mm->xform_format = p_transform_format;
	mm->has_color = p_color_format != VS::MULTIMESH_COLOR_NONE;
	mm->color_8bit = p_color_format == VS::MULTIMESH_COLOR_8BIT;
	mm->has_custom = p_data != VS::MULTIMESH_CUSTOM_DATA_NONE;
	mm->xforms.resize(p_instances);
	mm->colors.resize(p_instances);
	for (int i = 0; i < p_instances; i++) {
		mm->xforms.write[i] = Transform2D();
		mm->colors.write[i] = Color(1, 1, 1, 1);
	}
	// kept so bulk arrays can be decoded
	mm->visible = -1;
	// custom data layout (4 floats, or one packed float for the 8-bit form) is skipped when decoding
	mm->has_custom = p_data != VS::MULTIMESH_CUSTOM_DATA_NONE;
	if (p_data == VS::MULTIMESH_CUSTOM_DATA_8BIT) mm->has_custom = true;
}

int RasterizerStorageSW::multimesh_get_instance_count(RID p_multimesh) const {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND_V(!mm, 0);
	return mm->instances;
}

void RasterizerStorageSW::multimesh_set_mesh(RID p_multimesh, RID p_mesh) {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND(!mm);
	mm->mesh = p_mesh;
}

void RasterizerStorageSW::multimesh_instance_set_transform_2d(RID p_multimesh, int p_index, const Transform2D &p_transform) {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND(!mm);
	ERR_FAIL_INDEX(p_index, mm->instances);
	mm->xforms.write[p_index] = p_transform;
}

void RasterizerStorageSW::multimesh_instance_set_color(RID p_multimesh, int p_index, const Color &p_color) {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND(!mm);
	ERR_FAIL_INDEX(p_index, mm->instances);
	mm->colors.write[p_index] = p_color;
}

RID RasterizerStorageSW::multimesh_get_mesh(RID p_multimesh) const {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND_V(!mm, RID());
	return mm->mesh;
}

Transform2D RasterizerStorageSW::multimesh_instance_get_transform_2d(RID p_multimesh, int p_index) const {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND_V(!mm, Transform2D());
	ERR_FAIL_INDEX_V(p_index, mm->instances, Transform2D());
	return mm->xforms[p_index];
}

Color RasterizerStorageSW::multimesh_instance_get_color(RID p_multimesh, int p_index) const {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND_V(!mm, Color());
	ERR_FAIL_INDEX_V(p_index, mm->instances, Color());
	return mm->colors[p_index];
}

void RasterizerStorageSW::multimesh_set_as_bulk_array(RID p_multimesh, const PoolVector<float> &p_array) {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND(!mm);
	if (mm->xform_format != VS::MULTIMESH_TRANSFORM_2D) return;
	int stride = 8;
	if (mm->has_color) stride += mm->color_8bit ? 1 : 4;
	if (mm->has_custom) stride += 4; // float form; the 8-bit form packs into one float, handled by the same stride only for float data
	int count = p_array.size() / stride;
	if (count > mm->instances) count = mm->instances;
	PoolVector<float>::Read r = p_array.read();
	const float *f = r.ptr();
	for (int i = 0; i < count; i++) {
		const float *p = f + (size_t)i * stride;
		Transform2D t;
		t.elements[0] = Vector2(p[0], p[4]);
		t.elements[1] = Vector2(p[1], p[5]);
		t.elements[2] = Vector2(p[3], p[7]);
		mm->xforms.write[i] = t;
		if (mm->has_color) {
			if (mm->color_8bit) {
				uint8_t b[4];
				memcpy(b, p + 8, 4);
				mm->colors.write[i] = Color(b[0] / 255.0, b[1] / 255.0, b[2] / 255.0, b[3] / 255.0);
			} else {
				mm->colors.write[i] = Color(p[8], p[9], p[10], p[11]);
			}
		}
	}
}

void RasterizerStorageSW::multimesh_set_visible_instances(RID p_multimesh, int p_visible) {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND(!mm);
	mm->visible = p_visible;
}

int RasterizerStorageSW::multimesh_get_visible_instances(RID p_multimesh) const {
	SWMultiMesh *mm = sw_multimesh_owner.getornull(p_multimesh);
	ERR_FAIL_COND_V(!mm, 0);
	return mm->visible;
}

AABB RasterizerStorageSW::multimesh_get_aabb(RID p_multimesh) const {
	// large enough that the item is never culled by its own bounds
	return AABB(Vector3(-4096, -4096, 0), Vector3(8192, 8192, 1));
}

/* ---------------- render targets ---------------- */

RID RasterizerStorageSW::render_target_create() {
	SWRenderTarget *rt = memnew(SWRenderTarget);
	SWTexture *t = memnew(SWTexture);
	t->rt = rt;
	rt->tex = t;
	rt->texture = sw_texture_owner.make_rid(t);
	return sw_rt_owner.make_rid(rt);
}

void RasterizerStorageSW::render_target_set_position(RID p_render_target, int p_x, int p_y) {
	SWRenderTarget *rt = sw_rt_owner.getornull(p_render_target);
	ERR_FAIL_COND(!rt);
	rt->x = p_x;
	rt->y = p_y;
}

void RasterizerStorageSW::render_target_set_size(RID p_render_target, int p_width, int p_height) {
	SWRenderTarget *rt = sw_rt_owner.getornull(p_render_target);
	ERR_FAIL_COND(!rt);
	if (rt->width == p_width && rt->height == p_height && rt->pix) return;
	if (rt->pix) memfree(rt->pix);
	rt->width = MAX(p_width, 1);
	rt->height = MAX(p_height, 1);
	rt->pix = (uint32_t *)memalloc((size_t)rt->width * rt->height * 4);
	memset(rt->pix, 0, (size_t)rt->width * rt->height * 4);
}

RID RasterizerStorageSW::render_target_get_texture(RID p_render_target) const {
	SWRenderTarget *rt = sw_rt_owner.getornull(p_render_target);
	ERR_FAIL_COND_V(!rt, RID());
	return rt->texture;
}

void RasterizerStorageSW::render_target_set_flag(RID p_render_target, RenderTargetFlags p_flag, bool p_value) {
	SWRenderTarget *rt = sw_rt_owner.getornull(p_render_target);
	ERR_FAIL_COND(!rt);
	if (p_flag == RENDER_TARGET_TRANSPARENT) rt->transparent = p_value;
}

bool RasterizerStorageSW::render_target_was_used(RID p_render_target) {
	SWRenderTarget *rt = sw_rt_owner.getornull(p_render_target);
	ERR_FAIL_COND_V(!rt, false);
	return rt->used;
}

void RasterizerStorageSW::render_target_clear_used(RID p_render_target) {
	SWRenderTarget *rt = sw_rt_owner.getornull(p_render_target);
	ERR_FAIL_COND(!rt);
	rt->used = false;
}

VS::InstanceType RasterizerStorageSW::get_base_type(RID p_rid) const {
	if (sw_mesh_owner.owns(p_rid)) return VS::INSTANCE_MESH;
	if (sw_multimesh_owner.owns(p_rid)) return VS::INSTANCE_MULTIMESH;
	return VS::INSTANCE_NONE;
}

bool RasterizerStorageSW::free(RID p_rid) {
	if (sw_texture_owner.owns(p_rid)) {
		SWTexture *t = sw_texture_owner.get(p_rid);
		if (t->rt) return true; // owned by its render target
		sw_texture_owner.free(p_rid);
		memdelete(t);
	} else if (sw_rt_owner.owns(p_rid)) {
		SWRenderTarget *rt = sw_rt_owner.get(p_rid);
		RID tex = rt->texture;
		SWTexture *t = rt->tex;
		sw_rt_owner.free(p_rid);
		memdelete(rt);
		sw_texture_owner.free(tex);
		memdelete(t);
	} else if (sw_mesh_owner.owns(p_rid)) {
		SWMesh *m = sw_mesh_owner.get(p_rid);
		sw_mesh_owner.free(p_rid);
		memdelete(m);
	} else if (sw_multimesh_owner.owns(p_rid)) {
		SWMultiMesh *m = sw_multimesh_owner.get(p_rid);
		sw_multimesh_owner.free(p_rid);
		memdelete(m);
	} else if (sw_shader_owner.owns(p_rid)) {
		SWShader *s = sw_shader_owner.get(p_rid);
		sw_shader_owner.free(p_rid);
		memdelete(s);
	} else if (sw_material_owner.owns(p_rid)) {
		SWMaterial *m = sw_material_owner.get(p_rid);
		sw_material_owner.free(p_rid);
		memdelete(m);
	} else {
		return false;
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* canvas                                                               */
/* ------------------------------------------------------------------ */

struct SWPerf {
	uint64_t render_us, blit_us;
	uint32_t renders, blits;
	uint32_t cmds[12];
	uint64_t rect_px, tri_px, rect_n, tri_n;
	uint64_t tex_us, rect_us, tri_us, item_us;
	uint32_t tex_n, rejected, items, items_culled;
	uint64_t px_solid, px_copy, px_gen, px_gen_k3, px_fast;
};
static bool g_perf_on = false;
static SWPerf g_perf = { 0, 0, 0, 0, { 0 }, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

struct RasterizerCanvasSW::State {
	SWRenderTarget *rt; // current target (NULL: nothing to draw to)
};

static RasterizerCanvasSW::State *g_state = NULL;

struct SWVertex {
	bool ok = true; // false: the position was not a usable number (NaN, infinity, absurdly far): such triangles are dropped, like a GPU does
	float x, y; // device pixels, already snapped
	float u, v; // texel units
	float r, g, b, a; // 0..1
};

struct SWClip {
	int x0, y0, x1, y1; // [x0,x1) x [y0,y1)
};

static _FORCE_INLINE_ int _ifloor(float v) {
	int i = (int)v;
	return (v < (float)i) ? i - 1 : i;
}

static _FORCE_INLINE_ int _snap(float v) {
	return _ifloor(v + 0.5f);
}

/* exact round(v / 255) for 0 <= v <= 65025 + 128 */
#define DIV255(t) (((t) + ((t) >> 8)) >> 8)

static _FORCE_INLINE_ uint32_t _blend(uint32_t dst, int sr, int sg, int sb, int sa, bool transparent_dst) {
	if (sa <= 0) return dst;
	int da = PX_A(dst);
	if (sa >= 255) {
		return PX_MAKE(sr, sg, sb, transparent_dst ? 255 : da);
	}
	int ia = 255 - sa;
	int tr = sr * sa + PX_R(dst) * ia + 128;
	int tg = sg * sa + PX_G(dst) * ia + 128;
	int tb = sb * sa + PX_B(dst) * ia + 128;
	int a = da;
	if (transparent_dst) {
		int ta = sa * 255 + da * ia + 128;
		a = DIV255(ta);
	}
	return PX_MAKE(DIV255(tr), DIV255(tg), DIV255(tb), a);
}

/* one colour with a constant alpha over a span of an opaque target: the same result as _blend() for every pixel, with
 * red and blue worked out together in one multiply (large see-through shapes: light cones, dimming panels) */
static _FORCE_INLINE_ void _blend_span(uint32_t *p, uint32_t *end, int sr, int sg, int sb, int sa) {
	uint32_t src_rb = (uint32_t)(sr * sa + 128) | ((uint32_t)(sb * sa + 128) << 16);
	uint32_t src_g = sg * sa + 128;
	uint32_t ia = 255 - sa;
	for (; p < end; p++) {
		uint32_t d = *p;
		uint32_t rb = src_rb + (d & 0x00ff00ffu) * ia;
		uint32_t g = src_g + ((d >> 8) & 255) * ia;
		rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
		g = (g + (g >> 8)) >> 8;
		*p = (d & 0xff000000u) | rb | (g << 8);
	}
}

static _FORCE_INLINE_ int _clamp255(float f) {
	int v = (int)(f * 255.0f + 0.5f);
	return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static _FORCE_INLINE_ int _ifloor_t(float v) {
	int i = (int)v;
	return (v < (float)i) ? i - 1 : i;
}

/* texel index for a coordinate along an axis of n texels: wrapped when tiling, clamped otherwise */
static bool g_wrap_axis = false;
static _FORCE_INLINE_ int _texel(float f, int n) {
	int i = _ifloor_t(f);
	if (g_wrap_axis) {
		i %= n;
		if (i < 0) i += n;
	} else {
		if (i < 0) i = 0;
		if (i >= n) i = n - 1;
	}
	return i;
}

struct Draw {
	uint32_t *pix;
	int w, h;
	bool transparent;
	SWClip clip;
	SWTexture *tex;
	uint32_t *tpx;
	int tw, th;
	bool wrap;
	bool no_fast = false; // self test: force the general path
	const uint64_t *mask = NULL; // triangles only: bit per 16-pixel column to draw, one word per 16 rows

	void set_texture(SWTexture *t, bool p_wrap) {
		tex = t;
		tpx = NULL;
		tw = th = 0;
		wrap = p_wrap;
		g_wrap_axis = p_wrap;
		if (t) {
			tpx = _tex_pixels(t, tw, th);
			if (!tpx) tex = NULL;
		}
	}

	_FORCE_INLINE_ uint32_t sample(float u, float v) const {
		int ix = _ifloor_t(u);
		int iy = _ifloor_t(v);
		if (wrap) {
			ix %= tw;
			if (ix < 0) ix += tw;
			iy %= th;
			if (iy < 0) iy += th;
		} else {
			if (ix < 0) ix = 0;
			if (ix >= tw) ix = tw - 1;
			if (iy < 0) iy = 0;
			if (iy >= th) iy = th - 1;
		}
		return tpx[(size_t)iy * tw + ix];
	}

	/* one triangle, vertices already in device space; pixel centres at +0.5, top-left fill rule.
	 * Scanline version: per row the covered span is found from the edge equations (and made exact with the same
	 * per-pixel test the reference uses at both ends), colour and uv run along the row as plane equations, and a flat
	 * opaque colour is written with plain stores. */
	/* one stretch [xs, xe) of row y of a triangle */
	_FORCE_INLINE_ void span(int y, int xs, int xe, bool flat, int fr, int fg, int fb, int fa, const float (*pl)[3]) {
		float py = y + 0.5f;
		uint32_t *row = pix + (size_t)y * w;
		if (flat) {
			if (fa >= 255 && !transparent) {
				uint32_t rgb = PX_MAKE(fr, fg, fb, 0);
				for (int x = xs; x < xe; x++) row[x] = (row[x] & 0xff000000u) | rgb;
			} else if (!transparent) {
				_blend_span(row + xs, row + xe, fr, fg, fb, fa);
			} else {
				for (int x = xs; x < xe; x++) row[x] = _blend(row[x], fr, fg, fb, fa, transparent);
			}
			return;
		}
		// Every value is worked out from the pixel's own position, not added up along the row: the result must not depend on
		// where a stretch starts, or a redrawn part of a shape could differ from the rest of it by a texel.
		float cr0 = pl[0][1] * py + pl[0][2];
		float cg0 = pl[1][1] * py + pl[1][2];
		float cb0 = pl[2][1] * py + pl[2][2];
		float ca0 = pl[3][1] * py + pl[3][2];
		float u0 = pl[4][1] * py + pl[4][2];
		float v0 = pl[5][1] * py + pl[5][2];
		float px = xs + 0.5f;
		for (int x = xs; x < xe; x++, px += 1.0f) {
			float cr = cr0 + pl[0][0] * px, cg = cg0 + pl[1][0] * px, cb = cb0 + pl[2][0] * px, ca = ca0 + pl[3][0] * px;
			int sr, sg, sb, sa;
			if (tpx) {
				uint32_t t = sample(u0 + pl[4][0] * px, v0 + pl[5][0] * px);
				sr = (int)(PX_R(t) * cr + 0.5f);
				sg = (int)(PX_G(t) * cg + 0.5f);
				sb = (int)(PX_B(t) * cb + 0.5f);
				sa = (int)(PX_A(t) * ca + 0.5f);
			} else {
				sr = _clamp255(cr);
				sg = _clamp255(cg);
				sb = _clamp255(cb);
				sa = _clamp255(ca);
			}
			if (sr > 255) sr = 255;
			if (sg > 255) sg = 255;
			if (sb > 255) sb = 255;
			if (sa > 255) sa = 255;
			if (sr < 0) sr = 0;
			if (sg < 0) sg = 0;
			if (sb < 0) sb = 0;
			if (sa < 0) sa = 0;
			row[x] = _blend(row[x], sr, sg, sb, sa, transparent);
		}
	}

	void triangle(const SWVertex &a, const SWVertex &b, const SWVertex &c) {
		if (!g_perf_on) {
			triangle_scan(a, b, c);
			return;
		}
		uint64_t _t0 = OS::get_singleton()->get_ticks_usec();
		triangle_scan(a, b, c);
		g_perf.tri_us += OS::get_singleton()->get_ticks_usec() - _t0;
	}

	void triangle_scan(const SWVertex &a, const SWVertex &b, const SWVertex &c) {
		if (!(a.ok && b.ok && c.ok)) return;
		float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
		if (area == 0.0f) return;
		const SWVertex *va = &a, *vb = &b, *vc = &c;
		if (area < 0) {
			vb = &c;
			vc = &b;
			area = -area;
		}
		int minx = _ifloor_t(MIN(va->x, MIN(vb->x, vc->x)));
		int maxx = _ifloor_t(MAX(va->x, MAX(vb->x, vc->x))) + 1;
		int miny = _ifloor_t(MIN(va->y, MIN(vb->y, vc->y)));
		int maxy = _ifloor_t(MAX(va->y, MAX(vb->y, vc->y))) + 1;
		if (minx < clip.x0) minx = clip.x0;
		if (miny < clip.y0) miny = clip.y0;
		if (maxx > clip.x1) maxx = clip.x1;
		if (maxy > clip.y1) maxy = clip.y1;
		if (minx >= maxx || miny >= maxy) return;

		g_perf.tri_n++;
		g_perf.tri_px += (uint64_t)(maxx - minx) * (maxy - miny);
		float inv_area = 1.0f / area;
		struct Edge {
			float a, b, c;
			bool bias;
		} e[3];
		const SWVertex *vs[3] = { va, vb, vc };
		for (int i = 0; i < 3; i++) {
			const SWVertex *p = vs[i];
			const SWVertex *q = vs[(i + 1) % 3];
			e[i].a = p->y - q->y;
			e[i].b = q->x - p->x;
			e[i].c = p->x * q->y - p->y * q->x;
			e[i].bias = !(e[i].a > 0 || (e[i].a == 0 && e[i].b > 0));
		}
		// the three weights: w0 (vertex a) uses e[1], w1 (vertex b) e[2], w2 (vertex c) e[0]
		const Edge *we[3] = { &e[1], &e[2], &e[0] };

		bool flat = !tpx && va->r == vb->r && vb->r == vc->r && va->g == vb->g && vb->g == vc->g && va->b == vb->b && vb->b == vc->b && va->a == vb->a && vb->a == vc->a;
		int fr = 0, fg = 0, fb = 0, fa = 0;
		if (flat) {
			fr = _clamp255(va->r);
			fg = _clamp255(va->g);
			fb = _clamp255(va->b);
			fa = _clamp255(va->a);
			if (fa <= 0) return;
		}
		// attribute planes: f(px, py) = fx * px + fy * py + fc
		float pl[6][3]; // r g b a u v
		if (!flat) {
			const float vals[6][3] = {
				{ va->r, vb->r, vc->r }, { va->g, vb->g, vc->g }, { va->b, vb->b, vc->b }, { va->a, vb->a, vc->a }, { va->u, vb->u, vc->u }, { va->v, vb->v, vc->v }
			};
			for (int k = 0; k < 6; k++) {
				pl[k][0] = (vals[k][0] * we[0]->a + vals[k][1] * we[1]->a + vals[k][2] * we[2]->a) * inv_area;
				pl[k][1] = (vals[k][0] * we[0]->b + vals[k][1] * we[1]->b + vals[k][2] * we[2]->b) * inv_area;
				pl[k][2] = (vals[k][0] * we[0]->c + vals[k][1] * we[1]->c + vals[k][2] * we[2]->c) * inv_area;
			}
		}

		for (int y = miny; y < maxy; y++) {
			float py = y + 0.5f;
			int xs = minx, xe = maxx;
			bool empty = false;
			for (int i = 0; i < 3; i++) {
				const Edge *ed = we[i];
				float K = ed->b * py + ed->c;
				if (ed->a == 0.0f) {
					if (K < 0 || (K == 0 && ed->bias)) {
						empty = true;
						break;
					}
				} else {
					float t = -K / ed->a - 0.5f; // x boundary (pixel index units)
					int fl = _ifloor_t(t);
					if (ed->a > 0) {
						int cx = ((float)fl < t) ? fl + 1 : fl; // ceil
						if (cx > xs) xs = cx;
					} else {
						if (fl + 1 < xe) xe = fl + 1;
					}
				}
			}
			if (empty) continue;
			if (xs < minx) xs = minx;
			if (xe > maxx) xe = maxx;
			// exact: make both ends agree with the reference per-pixel test
#define SW_COVERED(X)                                                                                         \
	([&](int xx) -> bool {                                                                                   \
		float px = xx + 0.5f;                                                                                 \
		for (int q = 0; q < 3; q++) {                                                                         \
			float wq = we[q]->a * px + we[q]->b * py + we[q]->c;                                              \
			if (wq < 0 || (wq == 0 && we[q]->bias)) return false;                                             \
		}                                                                                                     \
		return true;                                                                                          \
	})(X)
			while (xs < xe && !SW_COVERED(xs)) xs++;
			while (xs > minx && SW_COVERED(xs - 1)) xs--;
			while (xe > xs && !SW_COVERED(xe - 1)) xe--;
			while (xe < maxx && SW_COVERED(xe)) xe++;
#undef SW_COVERED
			if (xs >= xe) continue;

			if (!mask) {
				span(y, xs, xe, flat, fr, fg, fb, fa, pl);
				continue;
			}
			// only the columns that are being redrawn
			uint64_t m = mask[y >> 4] >> (xs >> 4);
			for (int tx = xs >> 4; m && (tx << 4) < xe; tx++, m >>= 1) {
				if (!(m & 1)) continue;
				int first = tx;
				while (m & 2) {
					m >>= 1;
					tx++;
				}
				int from = MAX(xs, first << 4), to = MIN(xe, (tx + 1) << 4);
				if (from < to) span(y, from, to, flat, fr, fg, fb, fa, pl);
			}
		}
	}

	/* reference per-pixel triangle (the first implementation); kept for the self test */
	void triangle_ref(const SWVertex &a, const SWVertex &b, const SWVertex &c) {
		if (!(a.ok && b.ok && c.ok)) return;
		float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
		if (area == 0.0f) return;
		const SWVertex *va = &a, *vb = &b, *vc = &c;
		if (area < 0) {
			vb = &c;
			vc = &b;
			area = -area;
		}
		int minx = _ifloor_t(MIN(va->x, MIN(vb->x, vc->x)));
		int maxx = _ifloor_t(MAX(va->x, MAX(vb->x, vc->x))) + 1;
		int miny = _ifloor_t(MIN(va->y, MIN(vb->y, vc->y)));
		int maxy = _ifloor_t(MAX(va->y, MAX(vb->y, vc->y))) + 1;
		if (minx < clip.x0) minx = clip.x0;
		if (miny < clip.y0) miny = clip.y0;
		if (maxx > clip.x1) maxx = clip.x1;
		if (maxy > clip.y1) maxy = clip.y1;
		if (minx >= maxx || miny >= maxy) return;

		// edge functions: e(p) = (p - v0) x (v1 - v0) form, positive inside for ccw (y down => cw visually, sign is consistent)
		float inv_area = 1.0f / area;
		// top-left rule: bias edges that are not top/left so shared edges are drawn once
		struct Edge {
			float a, b, c;
			bool bias;
		} e[3];
		const SWVertex *vs[3] = { va, vb, vc };
		for (int i = 0; i < 3; i++) {
			const SWVertex *p = vs[i];
			const SWVertex *q = vs[(i + 1) % 3];
			e[i].a = p->y - q->y;
			e[i].b = q->x - p->x;
			e[i].c = p->x * q->y - p->y * q->x;
			// the interior is where a*x + b*y + c >= 0 (area > 0); an edge is "top-left" when it runs towards -x on the top or down... approximated by sign test on the normal
			e[i].bias = !(e[i].a > 0 || (e[i].a == 0 && e[i].b > 0));
		}
		for (int y = miny; y < maxy; y++) {
			float py = y + 0.5f;
			uint32_t *row = pix + (size_t)y * w;
			for (int x = minx; x < maxx; x++) {
				float px = x + 0.5f;
				float w0 = e[1].a * px + e[1].b * py + e[1].c; // weight of vertex a (opposite edge b->c)
				float w1 = e[2].a * px + e[2].b * py + e[2].c; // vertex b
				float w2 = e[0].a * px + e[0].b * py + e[0].c; // vertex c
				if (w0 < 0 || w1 < 0 || w2 < 0) continue;
				if ((w0 == 0 && e[1].bias) || (w1 == 0 && e[2].bias) || (w2 == 0 && e[0].bias)) continue;
				float l0 = w0 * inv_area, l1 = w1 * inv_area, l2 = w2 * inv_area;
				float cr = va->r * l0 + vb->r * l1 + vc->r * l2;
				float cg = va->g * l0 + vb->g * l1 + vc->g * l2;
				float cb = va->b * l0 + vb->b * l1 + vc->b * l2;
				float ca = va->a * l0 + vb->a * l1 + vc->a * l2;
				int sr, sg, sb, sa;
				if (tpx) {
					float u = va->u * l0 + vb->u * l1 + vc->u * l2;
					float v = va->v * l0 + vb->v * l1 + vc->v * l2;
					uint32_t t = sample(u, v);
					sr = (int)(PX_R(t) * cr + 0.5f);
					sg = (int)(PX_G(t) * cg + 0.5f);
					sb = (int)(PX_B(t) * cb + 0.5f);
					sa = (int)(PX_A(t) * ca + 0.5f);
				} else {
					sr = _clamp255(cr);
					sg = _clamp255(cg);
					sb = _clamp255(cb);
					sa = _clamp255(ca);
				}
				if (sr > 255) sr = 255;
				if (sg > 255) sg = 255;
				if (sb > 255) sb = 255;
				if (sa > 255) sa = 255;
				row[x] = _blend(row[x], sr, sg, sb, sa, transparent);
			}
		}
	}

	/* axis-aligned, unrotated textured/coloured rectangle in device pixels with a linear uv mapping */
	/* axis-aligned, unrotated textured/coloured rectangle in device pixels with a linear uv mapping.
	 * The texel for each column and row is worked out once per rectangle, the pixel loop is integer only. */
	void rect(int X0, int Y0, int X1, int Y1, float su0, float sv0, float su1, float sv1, bool swap_uv, const Color &mod) {
		if (X1 <= X0 || Y1 <= Y0) return;
		if (!g_perf_on) {
			rect_inner(X0, Y0, X1, Y1, su0, sv0, su1, sv1, swap_uv, mod);
			return;
		}
		uint64_t _t0 = OS::get_singleton()->get_ticks_usec();
		rect_inner(X0, Y0, X1, Y1, su0, sv0, su1, sv1, swap_uv, mod);
		g_perf.rect_us += OS::get_singleton()->get_ticks_usec() - _t0;
	}

	void rect_inner(int X0, int Y0, int X1, int Y1, float su0, float sv0, float su1, float sv1, bool swap_uv, const Color &mod) {
		int cx0 = MAX(X0, clip.x0), cy0 = MAX(Y0, clip.y0);
		int cx1 = MIN(X1, clip.x1), cy1 = MIN(Y1, clip.y1);
		if (cx0 >= cx1 || cy0 >= cy1) return;
		int mr = _clamp255(mod.r), mg = _clamp255(mod.g), mb = _clamp255(mod.b), ma = _clamp255(mod.a);
		if (ma == 0) return;
		float W = (float)(X1 - X0), H = (float)(Y1 - Y0);
		int nx = cx1 - cx0, ny = cy1 - cy0;
		g_perf.rect_px += (uint64_t)nx * ny;
		g_perf.rect_n++;

		if (!tpx) {
			g_perf.px_solid += (uint64_t)nx * ny;
			uint32_t px = PX_MAKE(mr, mg, mb, 255);
			for (int y = cy0; y < cy1; y++) {
				uint32_t *row = pix + (size_t)y * w;
				if (ma == 255) {
					for (int x = cx0; x < cx1; x++) row[x] = transparent ? px : ((row[x] & 0xff000000u) | (px & 0x00ffffffu));
				} else if (!transparent) {
					_blend_span(row + cx0, row + cx1, mr, mg, mb, ma);
				} else {
					for (int x = cx0; x < cx1; x++) row[x] = _blend(row[x], mr, mg, mb, ma, transparent);
				}
			}
			return;
		}

		// 1:1 copy (glyphs, tiles, sprites at native size): texel = region origin + pixel offset, integers only
		if (!no_fast && !swap_uv && !wrap) {
			float fw = su1 - su0, fh = sv1 - sv0;
			float aw = fw < 0 ? -fw : fw, ah = fh < 0 ? -fh : fh;
			if (aw == W && ah == H && su0 == (float)(int)su0 && sv0 == (float)(int)sv0) {
				int dx = fw > 0 ? 1 : -1, dy = fh > 0 ? 1 : -1;
				int tx0 = dx > 0 ? (int)su0 + (cx0 - X0) : (int)su0 - (cx0 - X0) - 1;
				int ty0 = dy > 0 ? (int)sv0 + (cy0 - Y0) : (int)sv0 - (cy0 - Y0) - 1;
				int tx1 = tx0 + dx * (nx - 1), ty1 = ty0 + dy * (ny - 1);
				if (MIN(tx0, tx1) >= 0 && MAX(tx0, tx1) < tw && MIN(ty0, ty1) >= 0 && MAX(ty0, ty1) < th) {
					bool white = (mr == 255 && mg == 255 && mb == 255 && ma == 255);
					g_perf.px_copy += (uint64_t)nx * ny;
					if (white && dx > 0 && tex && tex->opaque) { // opaque and unmodulated: whole rows are copied as they are
						for (int j = 0; j < ny; j++) _row_copy(pix + (size_t)(cy0 + j) * w + cx0, tpx + (size_t)(ty0 + dy * j) * tw + tx0, nx);
						return;
					}
					for (int j = 0; j < ny; j++) {
						uint32_t *row = pix + (size_t)(cy0 + j) * w + cx0;
						const uint32_t *srow = tpx + (size_t)(ty0 + dy * j) * tw + tx0;
						for (int i = 0; i < nx; i++, srow += dx) {
							uint32_t t = *srow;
							int a = PX_A(t);
							if (a == 0) continue;
							if (white) {
								if (a == 255) {
									row[i] = transparent ? t : ((row[i] & 0xff000000u) | (t & 0x00ffffffu));
								} else {
									row[i] = _blend(row[i], PX_R(t), PX_G(t), PX_B(t), a, transparent);
								}
							} else {
								int sa = a * ma / 255;
								if (sa == 0) continue;
								row[i] = _blend(row[i], PX_R(t) * mr / 255, PX_G(t) * mg / 255, PX_B(t) * mb / 255, sa, transparent);
							}
						}
					}
					return;
				}
			}
		}

		g_perf.px_gen += (uint64_t)nx * ny;
		{
			float rx = (su1 - su0) / W, ry = (sv1 - sv0) / H;
			if (rx < 0) rx = -rx;
			if (ry < 0) ry = -ry;
			if (rx > 2.99f && rx < 3.01f && ry > 2.99f && ry < 3.01f) g_perf.px_gen_k3 += (uint64_t)nx * ny;
			static int shown = 0;
			if (g_perf_on && getenv("PT_BIGRECTS") && nx * ny > 20000 && shown < 400) {
				shown++;
				fprintf(stderr, "pt: bigrect opaque=%d wrap=%d %dx%d at %d,%d  tex %dx%d  su %.2f..%.2f sv %.2f..%.2f  ratio %.3f,%.3f mod %.2f,%.2f,%.2f,%.2f\n", tex ? (int)tex->opaque : -1, (int)wrap, nx, ny, cx0, cy0, tw, th, su0, su1, sv0, sv1, rx, ry, mod.r, mod.g, mod.b, mod.a);
			}
		}
		static Vector<int> xs_v, ys_v;
		if (xs_v.size() < nx) xs_v.resize(nx);
		if (ys_v.size() < ny) ys_v.resize(ny);
		int *xs = xs_v.ptrw();
		int *ys = ys_v.ptrw();
		// plain: columns give the u texel (x), rows the v texel (y); transposed: columns give v, rows give u
		for (int i = 0; i < nx; i++) {
			float s = (cx0 + i + 0.5f - X0) / W;
			float f = swap_uv ? (sv0 + (sv1 - sv0) * s) : (su0 + (su1 - su0) * s);
			xs[i] = _texel(f, swap_uv ? th : tw);
		}
		for (int j = 0; j < ny; j++) {
			float t = (cy0 + j + 0.5f - Y0) / H;
			float f = swap_uv ? (su0 + (su1 - su0) * t) : (sv0 + (sv1 - sv0) * t);
			ys[j] = _texel(f, swap_uv ? tw : th);
		}
		bool white = (mr == 255 && mg == 255 && mb == 255 && ma == 255);
		if (white && !swap_uv && tex && tex->row_kind) {
			// Unmodulated: rows of the texture are either all opaque (copied as they are), all clear (nothing to do) or mixed
			// (pixel by pixel below). A row that takes the same opaque texture row as the one above (magnified art) is a copy of
			// it. Alpha of the target is not used by anything for opaque pixels.
			static bool check = getenv("PT_CHECKFAST") != NULL;
			const uint8_t *rk = tex->row_kind;
			const uint32_t *prev_dst = NULL;
			int prev_sy = -1;
			for (int j = 0; j < ny; j++) {
				uint32_t *row = pix + (size_t)(cy0 + j) * w + cx0;
				int sy = ys[j];
				const uint32_t *srow = tpx + (size_t)sy * tw;
				if (rk[sy] == 2) {
					if (prev_dst && sy == prev_sy) {
						_row_copy(row, prev_dst, nx);
					} else {
						_row_gather(row, srow, xs, nx);
					}
					if (check) {
						for (int i = 0; i < nx; i++) {
							if (row[i] != srow[xs[i]]) {
								fprintf(stderr, "pt: CHECKFAST mismatch\n");
								break;
							}
						}
					}
					prev_dst = row;
					prev_sy = sy;
					g_perf.px_fast += nx;
					continue;
				}
				prev_dst = NULL;
				if (rk[sy] == 0) continue;
				for (int i = 0; i < nx; i++) {
					if (!(i & 7)) {
						SW_PFR(row + i + 16);
						SW_PFR(srow + xs[MIN(i + 16, nx - 1)]);
					}
					uint32_t t = srow[xs[i]];
					uint32_t a = t >> 24;
					if (a == 0) continue;
					if (a == 255) {
						row[i] = transparent ? t : ((row[i] & 0xff000000u) | (t & 0x00ffffffu));
					} else {
						row[i] = _blend(row[i], PX_R(t), PX_G(t), PX_B(t), (int)a, transparent);
					}
				}
			}
			return;
		}
		for (int j = 0; j < ny; j++) {
			uint32_t *row = pix + (size_t)(cy0 + j) * w + cx0;
			for (int i = 0; i < nx; i++) {
				uint32_t t = swap_uv ? tpx[(size_t)xs[i] * tw + ys[j]] : tpx[(size_t)ys[j] * tw + xs[i]];
				int a = PX_A(t);
				if (a == 0) continue;
				if (white) {
					if (a == 255) {
						row[i] = transparent ? t : ((row[i] & 0xff000000u) | (t & 0x00ffffffu));
					} else {
						row[i] = _blend(row[i], PX_R(t), PX_G(t), PX_B(t), a, transparent);
					}
				} else {
					int sa = a * ma / 255;
					if (sa == 0) continue;
					row[i] = _blend(row[i], PX_R(t) * mr / 255, PX_G(t) * mg / 255, PX_B(t) * mb / 255, sa, transparent);
				}
			}
		}
	}
};


/* PT_SELFTEST=1: the scanline triangle against the reference per-pixel triangle on random triangles (coverage must be
 * identical, colours within 2 levels), flat and shaded, with and without a texture, opaque and transparent targets. */
static void _selftest_triangles() {
	const int W = 160, H = 144;
	uint32_t seed = 12345;
	auto rnd = [&seed]() -> uint32_t {
		seed = seed * 1664525u + 1013904223u;
		return seed >> 8;
	};
	SWTexture *tex = memnew(SWTexture);
	tex->width = 32;
	tex->height = 32;
	tex->dirty = false;
	tex->px = (uint32_t *)memalloc(32 * 32 * 4);
	for (int i = 0; i < 32 * 32; i++) tex->px[i] = PX_MAKE(rnd() & 255, rnd() & 255, rnd() & 255, (rnd() & 3) ? 255 : (rnd() & 255));
	uint32_t *A = (uint32_t *)memalloc(W * H * 4);
	uint32_t *B = (uint32_t *)memalloc(W * H * 4);
	long bad_cov = 0, bad_col = 0, tris = 0, maxd = 0;
	long cls_px[6] = { 0 }, cls_bad[6] = { 0 }, cls_bad_cov[6] = { 0 }; // class = textured*2 + flat... see below
	for (int trial = 0; trial < 4000; trial++) {
		bool textured = trial % 3 == 1, flat = trial % 3 != 2, transparent = trial % 5 == 0;
		uint32_t bg = PX_MAKE(rnd() & 255, rnd() & 255, rnd() & 255, transparent ? (rnd() & 255) : 255);
		for (int i = 0; i < W * H; i++) A[i] = B[i] = bg;
		Draw da, db;
		Draw *ds[2] = { &da, &db };
		for (int k = 0; k < 2; k++) {
			Draw &d = *ds[k];
			d.pix = k == 0 ? A : B;
			d.w = W;
			d.h = H;
			d.transparent = transparent;
			d.clip.x0 = rnd() % 20;
			d.clip.y0 = rnd() % 20;
			d.clip.x1 = W - rnd() % 20;
			d.clip.y1 = H - rnd() % 20;
			d.tex = NULL;
			d.tpx = NULL;
			d.tw = d.th = 0;
			d.wrap = false;
			d.set_texture(textured ? tex : NULL, trial % 7 == 0);
		}
		// same clip for both
		db.clip = da.clip;
		SWVertex v[3];
		float fc[4] = { (rnd() & 255) / 255.0f, (rnd() & 255) / 255.0f, (rnd() & 255) / 255.0f, 0.2f + (rnd() % 200) / 250.0f };
		for (int i = 0; i < 3; i++) {
			v[i].x = (float)((int)(rnd() % 260) - 50);
			v[i].y = (float)((int)(rnd() % 240) - 50);
			v[i].u = (rnd() % 400) / 10.0f - 4;
			v[i].v = (rnd() % 400) / 10.0f - 4;
			bool f = flat;
			v[i].r = f ? fc[0] : (rnd() & 255) / 255.0f;
			v[i].g = f ? fc[1] : (rnd() & 255) / 255.0f;
			v[i].b = f ? fc[2] : (rnd() & 255) / 255.0f;
			v[i].a = f ? fc[3] : 0.3f + (rnd() % 180) / 255.0f;
		}
		da.triangle(v[0], v[1], v[2]);
		db.triangle_ref(v[0], v[1], v[2]);
		tris++;
		int cls = (textured ? 2 : 0) + (flat ? 1 : 0) + (transparent ? 4 : 0);
		cls = cls > 5 ? 5 : cls;
		for (int i = 0; i < W * H; i++) {
			if (B[i] != bg) cls_px[cls]++;
			if (A[i] == B[i]) continue;
			bool ca = A[i] != bg, cb = B[i] != bg;
			int d = MAX(MAX(abs((int)PX_R(A[i]) - (int)PX_R(B[i])), abs((int)PX_G(A[i]) - (int)PX_G(B[i]))), MAX(abs((int)PX_B(A[i]) - (int)PX_B(B[i])), abs((int)PX_A(A[i]) - (int)PX_A(B[i]))));
			if (d > maxd) maxd = d;
			if (ca != cb) { bad_cov++; cls_bad_cov[cls]++; }
			else if (d > 2) { bad_col++; cls_bad[cls]++; }
		}
	}
	for (int k = 0; k < 6; k++) fprintf(stderr, "pt: selftest class %d (bit0 flat, bit1 textured, bit2 transparent): covered px %ld, bad colour px %ld, coverage px %ld\n", k, cls_px[k], cls_bad[k], cls_bad_cov[k]);
	memfree(A);
	memfree(B);
	// untextured classes (0,1,4) must be exact; textured ones (2,3,5) may differ only in rare texel-boundary ties (< 0.05% of covered pixels)
	long tex_px = cls_px[2] + cls_px[3] + cls_px[5], tex_bad = cls_bad[2] + cls_bad[3] + cls_bad[5] + cls_bad_cov[2] + cls_bad_cov[3] + cls_bad_cov[5];
	bool triangles_ok = (cls_bad[0] + cls_bad[1] + cls_bad[4] + cls_bad_cov[0] + cls_bad_cov[1] + cls_bad_cov[4]) == 0 && tex_bad * 2000 < tex_px;
	fprintf(stderr, "pt: selftest triangles: %ld random triangles, coverage differences %ld, colour differences >2: %ld, max colour difference %ld => %s\n", tris, bad_cov, bad_col, maxd, triangles_ok ? "OK (untextured exact; textured within texel-boundary ties)" : "MISMATCH");
	memdelete(tex);
}


/* PT_SELFTEST=1 (second part): 1:1 integer fast path against the general rectangle path: must be bit-identical. */
static void _selftest_rects() {
	const int W = 160, H = 144;
	uint32_t seed = 777;
	auto rnd = [&seed]() -> uint32_t {
		seed = seed * 1664525u + 1013904223u;
		return seed >> 8;
	};
	SWTexture *tex = memnew(SWTexture);
	tex->width = 64;
	tex->height = 48;
	tex->dirty = false;
	tex->px = (uint32_t *)memalloc(64 * 48 * 4);
	for (int i = 0; i < 64 * 48; i++) tex->px[i] = PX_MAKE(rnd() & 255, rnd() & 255, rnd() & 255, (rnd() & 3) ? 255 : (rnd() & 255));
	uint32_t *A = (uint32_t *)memalloc(W * H * 4);
	uint32_t *B = (uint32_t *)memalloc(W * H * 4);
	long bad = 0, n = 0, fastable = 0;
	for (int trial = 0; trial < 6000; trial++) {
		bool transparent = trial % 4 == 0;
		uint32_t bg = PX_MAKE(rnd() & 255, rnd() & 255, rnd() & 255, transparent ? (rnd() & 255) : 255);
		for (int i = 0; i < W * H; i++) A[i] = B[i] = bg;
		Draw da, db;
		Draw *ds[2] = { &da, &db };
		for (int k = 0; k < 2; k++) {
			Draw &d = *ds[k];
			d.pix = k == 0 ? A : B;
			d.w = W;
			d.h = H;
			d.transparent = transparent;
			d.clip.x0 = 5;
			d.clip.y0 = 4;
			d.clip.x1 = W - 6;
			d.clip.y1 = H - 3;
			d.tex = NULL;
			d.tpx = NULL;
			d.wrap = false;
			d.set_texture(tex, false);
			d.no_fast = (k == 1);
		}
		int rw = 1 + rnd() % 30, rh = 1 + rnd() % 30;
		int sx = rnd() % (64 - rw + 1), sy = rnd() % (48 - rh + 1);
		bool fh = rnd() & 1, fv = rnd() & 1;
		int X0 = (int)(rnd() % 200) - 20, Y0 = (int)(rnd() % 180) - 20;
		float su0 = fh ? sx + rw : sx, su1 = fh ? sx : sx + rw, sv0 = fv ? sy + rh : sy, sv1 = fv ? sy : sy + rh;
		Color mod = (trial % 3 == 0) ? Color(1, 1, 1, 1) : Color((rnd() & 255) / 255.0f, (rnd() & 255) / 255.0f, (rnd() & 255) / 255.0f, 0.3f + (rnd() % 170) / 255.0f);
		da.rect(X0, Y0, X0 + rw, Y0 + rh, su0, sv0, su1, sv1, false, mod);
		db.rect(X0, Y0, X0 + rw, Y0 + rh, su0, sv0, su1, sv1, false, mod);
		n++;
		if (memcmp(A, B, W * H * 4) != 0) bad++;
		else fastable++;
	}
	memfree(A);
	memfree(B);
	fprintf(stderr, "pt: selftest rects: %ld random 1:1 rects (flips, clipping, alpha, modulate), %ld differ from the general path => %s\n", n, bad, bad == 0 ? "OK" : "MISMATCH");
	memdelete(tex);
}

static _FORCE_INLINE_ SWVertex _vtx(const Transform2D &xf, const Vector2 &p, float u, float v, const Color &c) {
	Vector2 d = xf.xform(p);
	SWVertex o;
	if (!(d.x > -100000.0f && d.x < 100000.0f && d.y > -100000.0f && d.y < 100000.0f)) { // also false for NaN
		o.ok = false;
		d = Vector2(0, 0);
	}
	o.x = (float)_snap(d.x);
	o.y = (float)_snap(d.y);
	o.u = u;
	o.v = v;
	o.r = c.r;
	o.g = c.g;
	o.b = c.b;
	o.a = c.a;
	return o;
}

static _FORCE_INLINE_ Color _mul(const Color &a, const Color &b) {
	return Color(a.r * b.r, a.g * b.g, a.b * b.b, a.a * b.a);
}

/* A textured quad given by its destination rect (local space) and a source rect in texels. */
static void _draw_quad(Draw &d, const Transform2D &xf, const Rect2 &dst, const Rect2 &src, bool flip_h, bool flip_v, bool transpose, const Color &mod) {
	float su0 = src.position.x, su1 = src.position.x + src.size.x;
	float sv0 = src.position.y, sv1 = src.position.y + src.size.y;
	if (flip_h) SWAP(su0, su1);
	if (flip_v) SWAP(sv0, sv1);

	bool axis = Math::abs(xf.elements[0].y) < 1e-6f && Math::abs(xf.elements[1].x) < 1e-6f;
	if (axis) {
		Vector2 p0 = xf.xform(dst.position);
		Vector2 p1 = xf.xform(dst.position + dst.size);
		int X0 = _snap(p0.x), X1 = _snap(p1.x), Y0 = _snap(p0.y), Y1 = _snap(p1.y);
		if (X1 < X0) {
			SWAP(X0, X1);
			// mirrored: the uv run reverses
			if (!transpose) SWAP(su0, su1);
			else SWAP(sv0, sv1);
		}
		if (Y1 < Y0) {
			SWAP(Y0, Y1);
			if (!transpose) SWAP(sv0, sv1);
			else SWAP(su0, su1);
		}
		d.rect(X0, Y0, X1, Y1, su0, sv0, su1, sv1, transpose, mod);
		return;
	}

	// general: four corners, two triangles. (s,t) run along the destination x and y
	Vector2 c[4] = { dst.position, dst.position + Vector2(dst.size.x, 0), dst.position + dst.size, dst.position + Vector2(0, dst.size.y) };
	float st[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	SWVertex v[4];
	for (int i = 0; i < 4; i++) {
		float s = st[i][0], t = st[i][1];
		float u, vv;
		if (transpose) {
			u = su0 + (su1 - su0) * t;
			vv = sv0 + (sv1 - sv0) * s;
		} else {
			u = su0 + (su1 - su0) * s;
			vv = sv0 + (sv1 - sv0) * t;
		}
		v[i] = _vtx(xf, c[i], u, vv, mod);
	}
	d.triangle(v[0], v[1], v[2]);
	d.triangle(v[0], v[2], v[3]);
}

/* ---- "light only" items ----
 * The lights that reach the item are first combined into one coverage mask (MIX blending of the same item over itself
 * with alphas a1, a2 ... is the same as one blend with 1 - (1-a1)(1-a2)...), the item is drawn into a scratch buffer, and
 * the scratch buffer is blended onto the target through the mask. Light textures are taken as white with an alpha shape;
 * the light's colour tints the result. */
struct SWLightMask {
	uint8_t *mask = NULL;
	uint32_t *scratch = NULL;
	size_t size = 0;
	Color tint;

	void reserve(size_t p_n) {
		if (p_n <= size) return;
		if (mask) memfree(mask);
		if (scratch) memfree(scratch);
		size = p_n;
		mask = (uint8_t *)memalloc(p_n);
		scratch = (uint32_t *)memalloc(p_n * 4);
	}

	/* true if any pixel of `area` is lit */
	bool build(RasterizerStorageSW *storage, const RasterizerCanvas::Item *ci, int p_z, RasterizerCanvas::Light *const *p_lights, int p_light_count, const SWClip &area, int w) {
		for (int y = area.y0; y < area.y1; y++) memset(mask + (size_t)y * w + area.x0, 0, area.x1 - area.x0);
		bool any = false;
		for (int n = 0; n < p_light_count; n++) {
			RasterizerCanvas::Light *l = p_lights[n];
			if (l->mode != VS::CANVAS_LIGHT_MODE_MIX || !(ci->light_mask & l->item_mask) || p_z < l->z_min || p_z > l->z_max) continue;
			SWTexture *t = storage->sw_texture_owner.getornull(l->texture);
			if (!t) continue;
			int tw, th;
			const uint32_t *tpx = _tex_pixels(t, tw, th);
			if (!tpx) continue;
			int strength = _clamp255(l->color.a * l->energy);
			if (!strength) continue;
			Rect2 lr = l->xform_cache.xform(l->rect_cache);
			int x0 = MAX(area.x0, _ifloor_t(lr.position.x)), x1 = MIN(area.x1, _ifloor_t(lr.position.x + lr.size.x) + 1);
			int y0 = MAX(area.y0, _ifloor_t(lr.position.y)), y1 = MIN(area.y1, _ifloor_t(lr.position.y + lr.size.y) + 1);
			if (x0 >= x1 || y0 >= y1) continue;
			const Transform2D &m = l->light_shader_xform; // screen pixel -> 0..1 across the light texture
			float dux = m.elements[0].x * tw, dvx = m.elements[0].y * th;
			for (int y = y0; y < y1; y++) {
				Vector2 start = m.xform(Vector2(x0 + 0.5f, y + 0.5f));
				float u = start.x * tw, v = start.y * th;
				uint8_t *row = mask + (size_t)y * w;
				for (int x = x0; x < x1; x++, u += dux, v += dvx) {
					if (!(u >= 0 && v >= 0 && u < tw && v < th)) continue;
					int a = PX_A(tpx[(size_t)(int)v * tw + (int)u]);
					if (!a) continue;
					if (strength != 255) a = a * strength / 255;
					int have = row[x];
					row[x] = a >= 255 ? 255 : have + (255 - have) * a / 255;
					any = true;
				}
			}
			tint = l->color;
		}
		return any;
	}

	void compose(uint32_t *dst, const SWClip &area, int w, bool transparent) {
		int tr = _clamp255(tint.r), tg = _clamp255(tint.g), tb = _clamp255(tint.b);
		bool white = tr == 255 && tg == 255 && tb == 255;
		for (int y = area.y0; y < area.y1; y++) {
			for (size_t i = (size_t)y * w + area.x0, end = (size_t)y * w + area.x1; i < end; i++) {
				int m = mask[i];
				if (!m) continue;
				uint32_t s = scratch[i];
				int a = PX_A(s);
				if (m != 255) a = a * m / 255;
				if (!a) continue;
				if (white) {
					dst[i] = _blend(dst[i], PX_R(s), PX_G(s), PX_B(s), a, transparent);
				} else {
					dst[i] = _blend(dst[i], PX_R(s) * tr / 255, PX_G(s) * tg / 255, PX_B(s) * tb / 255, a, transparent);
				}
			}
		}
	}
};

static SWLightMask g_light_mask;

/* an item with a screen-reading shader: hand each of its rectangles to the game's CPU version of the effect */
static void _screen_effect(RasterizerStorageSW *storage, const RasterizerCanvas::Item *ci, RID p_material, const Color &p_mod, Draw &d) {
	SWMaterial *m = storage->sw_material_owner.getornull(p_material);
	if (!m) return;
	SWShader *shader = storage->sw_shader_owner.getornull(m->shader);
	if (!shader) return;
	const Transform2D &xf = ci->final_transform;
	if (!(Math::abs(xf.elements[0].y) < 1e-6f && Math::abs(xf.elements[1].x) < 1e-6f)) return;
	for (int i = 0; i < ci->commands.size(); i++) {
		if (ci->commands[i]->type != RasterizerCanvas::Item::Command::TYPE_RECT) continue;
		const RasterizerCanvas::Item::CommandRect *r = static_cast<const RasterizerCanvas::Item::CommandRect *>(ci->commands[i]);
		SWScreenRect q;
		q.code = &shader->code;
		q.params = &m->params;
		q.pix = d.pix;
		q.width = d.w;
		q.height = d.h;
		q.transparent = d.transparent;
		Vector2 p0 = xf.xform(r->rect.position), p1 = xf.xform(r->rect.position + r->rect.size);
		q.x0 = _snap(MIN(p0.x, p1.x));
		q.y0 = _snap(MIN(p0.y, p1.y));
		q.x1 = _snap(MAX(p0.x, p1.x));
		q.y1 = _snap(MAX(p0.y, p1.y));
		q.clip_x0 = d.clip.x0;
		q.clip_y0 = d.clip.y0;
		q.clip_x1 = d.clip.x1;
		q.clip_y1 = d.clip.y1;
		SWTexture *t = storage->sw_texture_owner.getornull(r->texture);
		d.set_texture(t, false);
		q.tex = d.tpx;
		q.tex_w = d.tw;
		q.tex_h = d.th;
		bool region = r->flags & RasterizerCanvas::CANVAS_RECT_REGION;
		q.src_x = region ? (int)r->source.position.x : 0;
		q.src_y = region ? (int)r->source.position.y : 0;
		q.src_w = region ? (int)r->source.size.x : d.tw;
		q.src_h = region ? (int)r->source.size.y : d.th;
		q.alpha = r->modulate.a * p_mod.a;
		sw_screen_effect(q);
	}
}

/* one command of a canvas item (for a multimesh: one instance) */
static void _draw_command(Draw &d, RasterizerStorageSW *storage, RasterizerCanvas::Item::Command *cmd, const Transform2D &xf, const Color &item_mod, int instance) {
	switch (cmd->type) {

		case RasterizerCanvas::Item::Command::TYPE_RECT: {
			RasterizerCanvas::Item::CommandRect *r = static_cast<RasterizerCanvas::Item::CommandRect *>(cmd);
			SWTexture *tex = storage->sw_texture_owner.getornull(r->texture);
			bool tile = r->flags & RasterizerCanvas::CANVAS_RECT_TILE;
			d.set_texture(tex, tile);
			Color mod = _mul(r->modulate, item_mod);
			Rect2 src(0, 0, 1, 1);
			if (d.tpx) {
				if (r->flags & RasterizerCanvas::CANVAS_RECT_REGION) {
					src = r->source;
				} else if (tile) {
					src = Rect2(0, 0, r->rect.size.x, r->rect.size.y);
				} else {
					src = Rect2(0, 0, d.tw, d.th);
				}
			}
			_draw_quad(d, xf, r->rect, src, r->flags & RasterizerCanvas::CANVAS_RECT_FLIP_H, r->flags & RasterizerCanvas::CANVAS_RECT_FLIP_V, r->flags & RasterizerCanvas::CANVAS_RECT_TRANSPOSE, mod);
		} break;

		case RasterizerCanvas::Item::Command::TYPE_NINEPATCH: {
			RasterizerCanvas::Item::CommandNinePatch *n = static_cast<RasterizerCanvas::Item::CommandNinePatch *>(cmd);
			SWTexture *tex = storage->sw_texture_owner.getornull(n->texture);
			d.set_texture(tex, false);
			Color mod = _mul(n->color, item_mod);
			Rect2 src = n->source;
			if (d.tpx && (src.size.x == 0 || src.size.y == 0)) src = Rect2(0, 0, d.tw, d.th);
			if (!d.tpx) src = Rect2(0, 0, 1, 1);
			float ml = n->margin[MARGIN_LEFT], mt = n->margin[MARGIN_TOP], mr = n->margin[MARGIN_RIGHT], mb = n->margin[MARGIN_BOTTOM];
			const Rect2 &dr = n->rect;
			float dx[4] = { dr.position.x, dr.position.x + ml, dr.position.x + dr.size.x - mr, dr.position.x + dr.size.x };
			float dy[4] = { dr.position.y, dr.position.y + mt, dr.position.y + dr.size.y - mb, dr.position.y + dr.size.y };
			float sx[4] = { src.position.x, src.position.x + ml, src.position.x + src.size.x - mr, src.position.x + src.size.x };
			float sy[4] = { src.position.y, src.position.y + mt, src.position.y + src.size.y - mb, src.position.y + src.size.y };
			for (int j = 0; j < 3; j++) {
				for (int i = 0; i < 3; i++) {
					if (i == 1 && j == 1 && !n->draw_center) continue;
					Rect2 dst(dx[i], dy[j], dx[i + 1] - dx[i], dy[j + 1] - dy[j]);
					Rect2 s(sx[i], sy[j], sx[i + 1] - sx[i], sy[j + 1] - sy[j]);
					if (dst.size.x <= 0 || dst.size.y <= 0) continue;
					_draw_quad(d, xf, dst, s, false, false, false, mod);
				}
			}
		} break;

		case RasterizerCanvas::Item::Command::TYPE_LINE: {
			RasterizerCanvas::Item::CommandLine *l = static_cast<RasterizerCanvas::Item::CommandLine *>(cmd);
			d.set_texture(NULL, false);
			Color c = _mul(l->color, item_mod);
			float wd = MAX(l->width, 1.0f);
			Vector2 dir = (l->to - l->from);
			float len = dir.length();
			if (len <= 0.0001f) break;
			Vector2 n = Vector2(-dir.y, dir.x) / len * (wd * 0.5f);
			Vector2 p0 = l->from + n, p1 = l->from - n, p2 = l->to - n, p3 = l->to + n;
			SWVertex v0 = _vtx(xf, p0, 0, 0, c), v1 = _vtx(xf, p1, 0, 0, c), v2 = _vtx(xf, p2, 0, 0, c), v3 = _vtx(xf, p3, 0, 0, c);
			d.triangle(v0, v1, v2);
			d.triangle(v0, v2, v3);
		} break;

		case RasterizerCanvas::Item::Command::TYPE_POLYLINE: {
			RasterizerCanvas::Item::CommandPolyLine *pl = static_cast<RasterizerCanvas::Item::CommandPolyLine *>(cmd);
			d.set_texture(NULL, false);
			if (pl->triangles.size()) {
				int nt = pl->triangles.size() / 3;
				for (int t = 0; t < nt; t++) {
					SWVertex v[3];
					for (int k = 0; k < 3; k++) {
						Color c = pl->triangle_colors.size() > t * 3 + k ? pl->triangle_colors[t * 3 + k] : Color(1, 1, 1, 1);
						v[k] = _vtx(xf, pl->triangles[t * 3 + k], 0, 0, _mul(c, item_mod));
					}
					d.triangle(v[0], v[1], v[2]);
				}
			} else {
				int nl = pl->lines.size();
				int step = pl->multiline ? 2 : 1;
				for (int k = 0; k + 1 < nl; k += step) {
					Color c = pl->line_colors.size() > k ? pl->line_colors[k] : Color(1, 1, 1, 1);
					c = _mul(c, item_mod);
					Vector2 a = xf.xform(pl->lines[k]), b = xf.xform(pl->lines[k + 1]);
					// one pixel wide: thin quad in device space
					Vector2 dir = b - a;
					float len = dir.length();
					if (len < 0.0001f) continue;
					Vector2 nn = Vector2(-dir.y, dir.x) / len * 0.5f;
					Transform2D id;
					SWVertex v0 = _vtx(id, a + nn, 0, 0, c), v1 = _vtx(id, a - nn, 0, 0, c), v2 = _vtx(id, b - nn, 0, 0, c), v3 = _vtx(id, b + nn, 0, 0, c);
					d.triangle(v0, v1, v2);
					d.triangle(v0, v2, v3);
				}
			}
		} break;

		case RasterizerCanvas::Item::Command::TYPE_PRIMITIVE: {
			RasterizerCanvas::Item::CommandPrimitive *p = static_cast<RasterizerCanvas::Item::CommandPrimitive *>(cmd);
			SWTexture *tex = storage->sw_texture_owner.getornull(p->texture);
			d.set_texture(tex, false);
			int np = p->points.size();
			SWVertex v[4];
			for (int k = 0; k < np && k < 4; k++) {
				Color c = p->colors.size() == np ? p->colors[k] : (p->colors.size() ? p->colors[0] : Color(1, 1, 1, 1));
				Vector2 uv = p->uvs.size() == np ? p->uvs[k] : Vector2();
				v[k] = _vtx(xf, p->points[k], uv.x * d.tw, uv.y * d.th, _mul(c, item_mod));
			}
			if (np == 3) {
				d.triangle(v[0], v[1], v[2]);
			} else if (np == 4) {
				d.triangle(v[0], v[1], v[2]);
				d.triangle(v[0], v[2], v[3]);
			} else if (np == 2) {
				// a line of the given width
				Vector2 a = p->points[0], b = p->points[1];
				Vector2 dir = b - a;
				float len = dir.length();
				if (len > 0.0001f) {
					Vector2 nn = Vector2(-dir.y, dir.x) / len * (MAX(p->width, 1.0f) * 0.5f);
					Color c = _mul(p->colors.size() ? p->colors[0] : Color(1, 1, 1, 1), item_mod);
					d.set_texture(NULL, false);
					SWVertex q0 = _vtx(xf, a + nn, 0, 0, c), q1 = _vtx(xf, a - nn, 0, 0, c), q2 = _vtx(xf, b - nn, 0, 0, c), q3 = _vtx(xf, b + nn, 0, 0, c);
					d.triangle(q0, q1, q2);
					d.triangle(q0, q2, q3);
				}
			}
		} break;

		case RasterizerCanvas::Item::Command::TYPE_POLYGON: {
			RasterizerCanvas::Item::CommandPolygon *p = static_cast<RasterizerCanvas::Item::CommandPolygon *>(cmd);
			SWTexture *tex = storage->sw_texture_owner.getornull(p->texture);
			d.set_texture(tex, false);
			int np = p->points.size();
			int ni = p->count > 0 ? p->count : p->indices.size();
			if (ni > p->indices.size()) ni = p->indices.size();
			for (int k = 0; k + 2 < ni; k += 3) {
				SWVertex v[3];
				bool ok = true;
				for (int j = 0; j < 3; j++) {
					int idx = p->indices[k + j];
					if (idx < 0 || idx >= np) {
						ok = false;
						break;
					}
					Color c = p->colors.size() == np ? p->colors[idx] : (p->colors.size() ? p->colors[0] : Color(1, 1, 1, 1));
					Vector2 uv = p->uvs.size() == np ? p->uvs[idx] : Vector2();
					v[j] = _vtx(xf, p->points[idx], uv.x * d.tw, uv.y * d.th, _mul(c, item_mod));
				}
				if (ok) d.triangle(v[0], v[1], v[2]);
			}
			if (p->antialiased && np > 2) {
				// like desktop GL: a one pixel outline over the fill (it keeps thin tips, e.g. of light cones, visible)
				d.set_texture(NULL, false);
				Transform2D id;
				for (int k = 0; k < np; k++) {
					int k2 = (k + 1) % np;
					Vector2 a = xf.xform(p->points[k]), b = xf.xform(p->points[k2]);
					Vector2 dir = b - a;
					float len = dir.length();
					if (!(len > 0.0001f)) continue;
					Vector2 nn = Vector2(-dir.y, dir.x) / len * 0.5f;
					Color c = p->colors.size() == np ? p->colors[k] : (p->colors.size() ? p->colors[0] : Color(1, 1, 1, 1));
					c = _mul(c, item_mod);
					SWVertex q0 = _vtx(id, a + nn, 0, 0, c), q1 = _vtx(id, a - nn, 0, 0, c), q2 = _vtx(id, b - nn, 0, 0, c), q3 = _vtx(id, b + nn, 0, 0, c);
					d.triangle(q0, q1, q2);
					d.triangle(q0, q2, q3);
				}
			}
		} break;

		case RasterizerCanvas::Item::Command::TYPE_CIRCLE: {
			RasterizerCanvas::Item::CommandCircle *c = static_cast<RasterizerCanvas::Item::CommandCircle *>(cmd);
			d.set_texture(NULL, false);
			Color col = _mul(c->color, item_mod);
			const int N = 24;
			SWVertex center = _vtx(xf, c->pos, 0, 0, col);
			SWVertex prev = _vtx(xf, c->pos + Vector2(c->radius, 0), 0, 0, col);
			for (int k = 1; k <= N; k++) {
				float a = Math_TAU * k / N;
				SWVertex cur = _vtx(xf, c->pos + Vector2(Math::cos(a), Math::sin(a)) * c->radius, 0, 0, col);
				d.triangle(center, prev, cur);
				prev = cur;
			}
		} break;

		case RasterizerCanvas::Item::Command::TYPE_MULTIMESH: {
			RasterizerCanvas::Item::CommandMultiMesh *m = static_cast<RasterizerCanvas::Item::CommandMultiMesh *>(cmd);
			SWMultiMesh *mm = storage->sw_multimesh_owner.getornull(m->multimesh);
			if (!mm || instance >= mm->instances) break;
			SWMesh *mesh = storage->sw_mesh_owner.getornull(mm->mesh);
			if (!mesh) break;
			SWTexture *tex = storage->sw_texture_owner.getornull(m->texture);
			d.set_texture(tex, false);
			Transform2D ixf = xf * mm->xforms[instance];
			Color ic = _mul(mm->colors[instance], item_mod);
			for (int s = 0; s < mesh->surfaces.size(); s++) {
				const SWMeshSurface &surf = mesh->surfaces[s];
				for (int k = 0; k + 2 < surf.indices.size(); k += 3) {
					SWVertex v[3];
					for (int j = 0; j < 3; j++) {
						int idx = surf.indices[k + j];
						const Vector2 &uv = surf.uvs[idx];
						v[j] = _vtx(ixf, surf.vertices[idx], uv.x * d.tw, uv.y * d.th, _mul(surf.colors[idx], ic));
					}
					d.triangle(v[0], v[1], v[2]);
				}
			}
		} break;

		default:
			break;
	}
}

/* ------------------------------------------------------------------ */
/* redraw only what changed
 *
 * canvas_render_items() only notes what is to be drawn: one "unit" per command (per instance for a multimesh, so every
 * particle counts on its own). When the viewport is finished each unit is hashed into the screen tiles it touches. A tile
 * whose units are the same as in the last frame keeps its pixels; the others are cleared and drawn again, units in
 * order, clipped to those tiles. Items that read or mask the screen (effects, "light only") are redrawn every frame.
 * PT_FULLREDRAW=1 redraws everything; PT_DIRTYCHECK=1 compares each frame with a complete redraw. */

#define SW_TILE 16
#define SW_TILES 64 // per axis: targets up to 1024 pixels

enum { SW_UNIT_COMMAND, SW_UNIT_LIGHT_ONLY, SW_UNIT_SCREEN_EFFECT };

struct SWUnit {
	RasterizerCanvas::Item *item;
	RasterizerCanvas::Item::Command *cmd;
	RID material;
	Transform2D xf;
	Color mod;
	SWClip clip; // the item's clip rectangle
	SWClip box; // where it can put pixels: its bounds inside that clip
	int kind, instance, z;
	int light_first, light_count;
	uint32_t hash;
	int spans; // -1: all of tx0..tx1 x ty0..ty1; else index of one column mask per row in g_spans
	uint8_t tx0, ty0, tx1, ty1; // tiles it touches, inclusive
};

static LocalVector<SWUnit> g_units;
static LocalVector<uint64_t> g_spans;
static LocalVector<RasterizerCanvas::Light *> g_lights;
static LocalVector<SWClip> g_dirty_rects; // redrawn by the last flush
static LocalVector<SWClip> g_blit_rects; // redrawn since the last copy to the screen
static SWRenderTarget *g_rec_rt = NULL; // target being recorded
static bool g_rec_cleared = false;
static uint32_t g_rec_clear_px = 0;
static SWRenderTarget *g_prev_rt = NULL;
static int g_prev_w = 0, g_prev_h = 0;
static uint32_t g_prev_clear_px = 0;
static bool g_prev_valid = false;
static uint32_t g_tile_hash[SW_TILES * SW_TILES];
static bool g_full_redraw = false, g_dirty_check = false;
static uint64_t g_perf_dirty_px = 0, g_perf_total_px = 0;
static uint32_t g_flush_no = 0;

/* The shift matters: a multiply only carries differences upwards, and round floats (0.4375, 1.0 ...) differ in their top
 * bits only, so without it equal changes to several values could cancel out and a changed tile would be kept. */
static _FORCE_INLINE_ uint32_t _mix(uint32_t h, uint32_t v) {
	h = (h ^ v) * 0x9E3779B1u;
	return h ^ (h >> 15);
}
static _FORCE_INLINE_ uint32_t _mix_f(uint32_t h, float f) {
	uint32_t v;
	memcpy(&v, &f, 4);
	return _mix(h, v);
}
static _FORCE_INLINE_ uint32_t _mix_v(uint32_t h, const Vector2 &p) {
	return _mix_f(_mix_f(h, p.x), p.y);
}
static _FORCE_INLINE_ uint32_t _mix_r(uint32_t h, const Rect2 &r) {
	return _mix_v(_mix_v(h, r.position), r.size);
}
static _FORCE_INLINE_ uint32_t _mix_c(uint32_t h, const Color &c) {
	return _mix_f(_mix_f(_mix_f(_mix_f(h, c.r), c.g), c.b), c.a);
}
static uint32_t _mix_tex(uint32_t h, RasterizerStorageSW *storage, RID p_texture) {
	SWTexture *t = storage->sw_texture_owner.getornull(p_texture);
	if (!t) return h;
	h = _mix(h, (uint32_t)(uintptr_t)t);
	return _mix(h, t->rt ? g_flush_no : t->stamp); // a viewport texture may change at any time
}

/* bounds of a command in target space; false when it draws nothing */
struct SWBounds {
	float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
	void add(const Vector2 &p) {
		if (p.x < x0) x0 = p.x;
		if (p.y < y0) y0 = p.y;
		if (p.x > x1) x1 = p.x;
		if (p.y > y1) y1 = p.y;
	}
	void add_rect(const Transform2D &xf, const Rect2 &r, float grow) {
		Vector2 a = r.position - Vector2(grow, grow), b = r.position + r.size + Vector2(grow, grow);
		add(xf.xform(a));
		add(xf.xform(Vector2(b.x, a.y)));
		add(xf.xform(b));
		add(xf.xform(Vector2(a.x, b.y)));
	}
	/* pixel box with a margin for rounding, inside `clip`; false when empty */
	bool box(const SWClip &clip, int grow, SWClip &r) const {
		if (!(x0 <= x1 && y0 <= y1)) return false;
		r.x0 = MAX(clip.x0, x0 > -100000.0f ? _ifloor_t(x0) - 1 - grow : clip.x0);
		r.y0 = MAX(clip.y0, y0 > -100000.0f ? _ifloor_t(y0) - 1 - grow : clip.y0);
		r.x1 = MIN(clip.x1, x1 < 100000.0f ? _ifloor_t(x1) + 2 + grow : clip.x1);
		r.y1 = MIN(clip.y1, y1 < 100000.0f ? _ifloor_t(y1) + 2 + grow : clip.y1);
		return r.x0 < r.x1 && r.y0 < r.y1;
	}
};

/* the tile columns a unit touches in tile row ty */
static _FORCE_INLINE_ uint64_t _columns(const SWUnit &u, int ty) {
	if (u.spans >= 0) return g_spans[u.spans + ty - u.ty0];
	return (((uint64_t)2 << u.tx1) - 1) & ~(((uint64_t)1 << u.tx0) - 1);
}

/* A polygon (a slanted light cone, say) often covers little of its bounding box: work out, for each row of tiles, the
 * columns its triangles reach. Stays inside the unit's own tile range. */
static void _polygon_spans(SWUnit &u, const RasterizerCanvas::Item::CommandPolygon *p, const Transform2D &xf) {
	int rows = u.ty1 - u.ty0 + 1;
	if (rows < 2 && u.tx1 - u.tx0 < 2) return;
	int np = p->points.size();
	int ni = p->count > 0 ? MIN(p->count, p->indices.size()) : p->indices.size();
	int first = g_spans.size();
	for (int r = 0; r < rows; r++) g_spans.push_back(0);
	const float grow = 2.0f; // rounding of the corners and the outline
	for (int k = 0; k + 2 < ni; k += 3) {
		Vector2 v[3];
		for (int j = 0; j < 3; j++) {
			int idx = p->indices[k + j];
			if (idx < 0 || idx >= np) return; // keep the whole box
			v[j] = xf.xform(p->points[idx]);
			if (!(Math::abs(v[j].x) < 100000.0f && Math::abs(v[j].y) < 100000.0f)) return;
		}
		for (int r = 0; r < rows; r++) {
			float top = (u.ty0 + r) * SW_TILE - grow, bottom = (u.ty0 + r + 1) * SW_TILE + grow;
			float lo = 1e30f, hi = -1e30f;
			for (int j = 0; j < 3; j++) {
				const Vector2 &a = v[j], &b = v[(j + 1) % 3];
				if (a.y >= top && a.y <= bottom) {
					lo = MIN(lo, a.x);
					hi = MAX(hi, a.x);
				}
				float edge[2] = { top, bottom };
				for (int e = 0; e < 2; e++) {
					if ((a.y - edge[e]) * (b.y - edge[e]) < 0) {
						float x = a.x + (b.x - a.x) * (edge[e] - a.y) / (b.y - a.y);
						lo = MIN(lo, x);
						hi = MAX(hi, x);
					}
				}
			}
			if (lo > hi) continue;
			int c0 = MAX((int)u.tx0, _ifloor_t((lo - grow) / SW_TILE)), c1 = MIN((int)u.tx1, _ifloor_t((hi + grow) / SW_TILE));
			if (c0 <= c1) g_spans[first + r] |= (((uint64_t)2 << c1) - 1) & ~(((uint64_t)1 << c0) - 1);
		}
	}
	u.spans = first;
}

static void _add_unit(SWUnit &u, const SWClip &box) {
	u.spans = -1;
	u.box = box;
	u.tx0 = MIN(box.x0 / SW_TILE, SW_TILES - 1);
	u.ty0 = MIN(box.y0 / SW_TILE, SW_TILES - 1);
	u.tx1 = MIN((box.x1 - 1) / SW_TILE, SW_TILES - 1);
	u.ty1 = MIN((box.y1 - 1) / SW_TILE, SW_TILES - 1);
	g_units.push_back(u);
}

/* note one command: its bounds and a hash of everything that decides its pixels */
static void _record_command(RasterizerStorageSW *storage, SWUnit &u, const Transform2D &xf) {
	RasterizerCanvas::Item::Command *cmd = u.cmd;
	u.xf = xf;
	uint32_t h = 2166136261u;
	h = _mix(h, cmd->type);
	h = _mix_v(_mix_v(_mix_v(h, xf.elements[0]), xf.elements[1]), xf.elements[2]);
	if (cmd->type != RasterizerCanvas::Item::Command::TYPE_RECT) h = _mix_c(h, u.mod);
	h = _mix(_mix(_mix(_mix(h, u.clip.x0), u.clip.y0), u.clip.x1), u.clip.y1);
	SWBounds b;
	SWClip box;

	switch (cmd->type) {
		case RasterizerCanvas::Item::Command::TYPE_RECT: {
			RasterizerCanvas::Item::CommandRect *r = static_cast<RasterizerCanvas::Item::CommandRect *>(cmd);
			b.add(xf.xform(r->rect.position));
			b.add(xf.xform(r->rect.position + r->rect.size));
			bool straight = Math::abs(xf.elements[0].y) < 1e-6f && Math::abs(xf.elements[1].x) < 1e-6f;
			if (!straight) b.add_rect(xf, r->rect, 0);
			if (!b.box(u.clip, 0, box)) return;
			h = _mix_r(_mix_r(h, r->rect), r->source);
			// An upright rectangle is drawn with its colour in 8 bits per channel, so hash that: a value creeping towards
			// its goal (a fading full-screen shade) then stops counting as a change once the pixels stop changing.
			Color c = _mul(r->modulate, u.mod);
			if (straight) h = _mix(h, (uint32_t)_clamp255(c.r) | (uint32_t)_clamp255(c.g) << 8 | (uint32_t)_clamp255(c.b) << 16 | (uint32_t)_clamp255(c.a) << 24);
			else h = _mix_c(h, c);
			h = _mix_tex(_mix(h, r->flags), storage, r->texture);
		} break;
		case RasterizerCanvas::Item::Command::TYPE_NINEPATCH: {
			RasterizerCanvas::Item::CommandNinePatch *n = static_cast<RasterizerCanvas::Item::CommandNinePatch *>(cmd);
			b.add_rect(xf, n->rect, 0);
			if (!b.box(u.clip, 0, box)) return;
			h = _mix_c(_mix_r(_mix_r(h, n->rect), n->source), n->color);
			for (int i = 0; i < 4; i++) h = _mix_f(h, n->margin[i]);
			h = _mix_tex(_mix(h, n->draw_center), storage, n->texture);
		} break;
		case RasterizerCanvas::Item::Command::TYPE_LINE: {
			RasterizerCanvas::Item::CommandLine *l = static_cast<RasterizerCanvas::Item::CommandLine *>(cmd);
			float grow = MAX(l->width, 1.0f);
			b.add_rect(xf, Rect2(l->from, Size2()), grow);
			b.add_rect(xf, Rect2(l->to, Size2()), grow);
			if (!b.box(u.clip, 1, box)) return;
			h = _mix_f(_mix_c(_mix_v(_mix_v(h, l->from), l->to), l->color), l->width);
		} break;
		case RasterizerCanvas::Item::Command::TYPE_POLYLINE: {
			RasterizerCanvas::Item::CommandPolyLine *pl = static_cast<RasterizerCanvas::Item::CommandPolyLine *>(cmd);
			for (int i = 0; i < pl->triangles.size(); i++) {
				b.add(xf.xform(pl->triangles[i]));
				h = _mix_v(h, pl->triangles[i]);
			}
			for (int i = 0; i < pl->lines.size(); i++) {
				b.add(xf.xform(pl->lines[i]));
				h = _mix_v(h, pl->lines[i]);
			}
			if (!b.box(u.clip, 1, box)) return;
			for (int i = 0; i < pl->triangle_colors.size(); i++) h = _mix_c(h, pl->triangle_colors[i]);
			for (int i = 0; i < pl->line_colors.size(); i++) h = _mix_c(h, pl->line_colors[i]);
			h = _mix(h, pl->multiline);
		} break;
		case RasterizerCanvas::Item::Command::TYPE_PRIMITIVE: {
			RasterizerCanvas::Item::CommandPrimitive *p = static_cast<RasterizerCanvas::Item::CommandPrimitive *>(cmd);
			for (int i = 0; i < p->points.size(); i++) {
				b.add_rect(xf, Rect2(p->points[i], Size2()), MAX(p->width, 1.0f));
				h = _mix_v(h, p->points[i]);
			}
			if (!b.box(u.clip, 1, box)) return;
			for (int i = 0; i < p->uvs.size(); i++) h = _mix_v(h, p->uvs[i]);
			for (int i = 0; i < p->colors.size(); i++) h = _mix_c(h, p->colors[i]);
			h = _mix_tex(_mix_f(h, p->width), storage, p->texture);
		} break;
		case RasterizerCanvas::Item::Command::TYPE_POLYGON: {
			RasterizerCanvas::Item::CommandPolygon *p = static_cast<RasterizerCanvas::Item::CommandPolygon *>(cmd);
			for (int i = 0; i < p->points.size(); i++) {
				b.add(xf.xform(p->points[i]));
				h = _mix_v(h, p->points[i]);
			}
			if (!b.box(u.clip, 1, box)) return;
			for (int i = 0; i < p->uvs.size(); i++) h = _mix_v(h, p->uvs[i]);
			for (int i = 0; i < p->colors.size(); i++) h = _mix_c(h, p->colors[i]);
			for (int i = 0; i < p->indices.size(); i++) h = _mix(h, p->indices[i]);
			h = _mix_tex(_mix(_mix(h, p->count), p->antialiased), storage, p->texture);
		} break;
		case RasterizerCanvas::Item::Command::TYPE_CIRCLE: {
			RasterizerCanvas::Item::CommandCircle *c = static_cast<RasterizerCanvas::Item::CommandCircle *>(cmd);
			b.add_rect(xf, Rect2(c->pos, Size2()), c->radius);
			if (!b.box(u.clip, 0, box)) return;
			h = _mix_c(_mix_f(_mix_v(h, c->pos), c->radius), c->color);
		} break;
		case RasterizerCanvas::Item::Command::TYPE_MULTIMESH: {
			RasterizerCanvas::Item::CommandMultiMesh *m = static_cast<RasterizerCanvas::Item::CommandMultiMesh *>(cmd);
			SWMultiMesh *mm = storage->sw_multimesh_owner.getornull(m->multimesh);
			if (!mm) return;
			SWMesh *mesh = storage->sw_mesh_owner.getornull(mm->mesh);
			if (!mesh || !mesh->surfaces.size()) return;
			h = _mix_tex(_mix(_mix(h, (uint32_t)(uintptr_t)mesh), mesh->surfaces.size()), storage, m->texture);
			int count = mm->visible < 0 ? mm->instances : MIN(mm->visible, mm->instances);
			for (int i = 0; i < count; i++) {
				if (mm->colors[i].a * u.mod.a <= 0.001f) continue;
				const Transform2D &t = mm->xforms[i];
				if (t.elements[0] == Vector2() && t.elements[1] == Vector2()) continue; // unused particle
				Transform2D ixf = xf * t;
				SWBounds ib;
				ib.add_rect(ixf, mesh->bounds, 0);
				if (!ib.box(u.clip, 0, box)) continue;
				u.instance = i;
				u.hash = _mix_c(_mix_v(_mix_v(_mix_v(h, ixf.elements[0]), ixf.elements[1]), ixf.elements[2]), mm->colors[i]);
				_add_unit(u, box);
			}
			return;
		}
		default:
			return;
	}
	u.instance = 0;
	u.hash = h;
	_add_unit(u, box);
	if (cmd->type == RasterizerCanvas::Item::Command::TYPE_POLYGON) _polygon_spans(g_units[g_units.size() - 1], static_cast<RasterizerCanvas::Item::CommandPolygon *>(cmd), xf);
}

void RasterizerCanvasSW::canvas_render_items(Item *p_item_list, int p_z, const Color &p_modulate, Light *p_light, const Transform2D &p_base_transform) {

	uint64_t t_start = OS::get_singleton()->get_ticks_usec();
	SWRenderTarget *rt = state->rt;
	if (!rt || !rt->pix) return;
	rt->used = true;
	g_rec_rt = rt;

	int light_first = g_lights.size();
	for (Light *l = p_light; l; l = l->next_ptr) g_lights.push_back(l); // the chain is rebuilt for every layer
	int light_count = g_lights.size() - light_first;

	while (p_item_list) {
		Item *ci = p_item_list;
		p_item_list = p_item_list->next;

		Color item_mod = _mul(ci->final_modulate, p_modulate);
		if (item_mod.a <= 0.001f) continue;

		SWClip clip = { 0, 0, rt->width, rt->height };
		if (ci->final_clip_owner) {
			const Rect2 &cr = ci->final_clip_owner->final_clip_rect;
			clip.x0 = MAX(0, (int)cr.position.x);
			clip.y0 = MAX(0, (int)cr.position.y);
			clip.x1 = MIN(rt->width, (int)(cr.position.x + cr.size.x));
			clip.y1 = MIN(rt->height, (int)(cr.position.y + cr.size.y));
		}

		Transform2D xf = ci->final_transform;

		SWUnit u;
		u.item = ci;
		u.cmd = NULL;
		u.mod = item_mod;
		u.clip = clip;
		u.instance = 0;
		u.z = p_z;
		u.light_first = light_first;
		u.light_count = light_count;

		const Item *material_owner = ci->material_owner ? ci->material_owner : ci;
		u.material = material_owner->material;
		int material = storage->material_kind(u.material);

		int ncmd = ci->commands.size();
		g_perf.items++;
		if (ncmd > 6) {
			// whole item off screen (tile map chunks mostly are): skip its commands without touching them
			Rect2 ir = xf.xform(ci->get_rect());
			if (ir.position.x > clip.x1 + 1 || ir.position.y > clip.y1 + 1 || ir.position.x + ir.size.x < clip.x0 - 1 || ir.position.y + ir.size.y < clip.y0 - 1) {
				g_perf.items_culled++;
				continue;
			}
		}

		if (material & (SW_SHADER_READS_SCREEN | SW_SHADER_LIGHT_ONLY)) {
			// one unit for the whole item, redrawn every frame
			bool effect = material & SW_SHADER_READS_SCREEN;
			if (!effect && !light_count) continue;
			SWBounds b;
			b.add_rect(xf, ci->get_rect(), 0);
			SWClip box;
			SWClip screen = { 0, 0, rt->width, rt->height };
			if (!b.box(effect ? screen : clip, effect ? SW_SCREEN_EFFECT_MARGIN : 0, box)) continue;
			u.kind = effect ? SW_UNIT_SCREEN_EFFECT : SW_UNIT_LIGHT_ONLY;
			u.xf = xf;
			u.hash = _mix(_mix(2166136261u, (uint32_t)(uintptr_t)ci), u.kind);
			_add_unit(u, box);
			continue;
		}

		u.kind = SW_UNIT_COMMAND;
		for (int i = 0; i < ncmd; i++) {
			Item::Command *cmd = ci->commands[i];
			g_perf.cmds[cmd->type]++;
			if (cmd->type == Item::Command::TYPE_TRANSFORM) {
				xf = ci->final_transform * static_cast<Item::CommandTransform *>(cmd)->xform;
				continue;
			}
			u.cmd = cmd;
			_record_command(storage, u, xf);
		}
	}
	g_perf.render_us += OS::get_singleton()->get_ticks_usec() - t_start;
}

/* draw one unit with the clip rectangle already set in d */
static void _draw_unit(Draw &d, RasterizerStorageSW *storage, const SWUnit &u) {
	if (u.kind == SW_UNIT_COMMAND) {
		_draw_command(d, storage, u.cmd, u.xf, u.mod, u.instance);
	} else if (u.kind == SW_UNIT_SCREEN_EFFECT) {
		_screen_effect(storage, u.item, u.material, u.mod, d);
	} else {
		// "light only": limit the work to the item's own area, draw it into the scratch buffer, blend it through the lights
		SWClip area = d.clip;
		Rect2 ir = u.xf.xform(u.item->get_rect());
		area.x0 = MAX(area.x0, _ifloor_t(ir.position.x));
		area.y0 = MAX(area.y0, _ifloor_t(ir.position.y));
		area.x1 = MIN(area.x1, _ifloor_t(ir.position.x + ir.size.x) + 1);
		area.y1 = MIN(area.y1, _ifloor_t(ir.position.y + ir.size.y) + 1);
		if (area.x0 >= area.x1 || area.y0 >= area.y1) return;
		g_light_mask.reserve((size_t)d.w * d.h);
		if (!g_light_mask.build(storage, u.item, u.z, g_lights.ptr() + u.light_first, u.light_count, area, d.w)) return;
		for (int y = area.y0; y < area.y1; y++) memset(g_light_mask.scratch + (size_t)y * d.w + area.x0, 0, (size_t)(area.x1 - area.x0) * 4);
		uint32_t *target = d.pix;
		bool transparent = d.transparent;
		d.pix = g_light_mask.scratch;
		d.transparent = true;
		d.clip = area;
		Transform2D xf = u.xf;
		for (int i = 0; i < u.item->commands.size(); i++) {
			RasterizerCanvas::Item::Command *cmd = u.item->commands[i];
			if (cmd->type == RasterizerCanvas::Item::Command::TYPE_TRANSFORM) {
				xf = u.xf * static_cast<RasterizerCanvas::Item::CommandTransform *>(cmd)->xform;
				continue;
			}
			_draw_command(d, storage, cmd, xf, u.mod, 0);
		}
		d.pix = target;
		d.transparent = transparent;
		g_light_mask.compose(target, area, d.w, transparent);
	}
}

/* commands drawn with triangle() only (rectangles go through rect(), which does not look at the mask) */
static _FORCE_INLINE_ bool _only_triangles(const RasterizerCanvas::Item::Command *cmd) {
	switch (cmd->type) {
		case RasterizerCanvas::Item::Command::TYPE_LINE:
		case RasterizerCanvas::Item::Command::TYPE_POLYLINE:
		case RasterizerCanvas::Item::Command::TYPE_PRIMITIVE:
		case RasterizerCanvas::Item::Command::TYPE_POLYGON:
		case RasterizerCanvas::Item::Command::TYPE_CIRCLE:
		case RasterizerCanvas::Item::Command::TYPE_MULTIMESH:
			return true;
		default:
			return false;
	}
}

static void _fill(uint32_t *pix, int w, const SWClip &r, uint32_t px) {
	for (int y = r.y0; y < r.y1; y++) {
		uint32_t *p = pix + (size_t)y * w + r.x0;
		_row_fill(p, p + (r.x1 - r.x0), px);
	}
}

static void _dirty_check(Draw d, RasterizerStorageSW *storage, SWRenderTarget *rt) {
	static uint32_t *full = NULL;
	static size_t full_n = 0;
	static uint32_t frames = 0, bad_frames = 0;
	size_t n = (size_t)rt->width * rt->height;
	if (n > full_n) {
		if (full) memfree(full);
		full = (uint32_t *)memalloc(n * 4);
		full_n = n;
	}
	SWClip all = { 0, 0, rt->width, rt->height };
	_fill(full, rt->width, all, g_rec_clear_px);
	d.pix = full;
	for (uint32_t i = 0; i < g_units.size(); i++) {
		d.clip = g_units[i].clip;
		_draw_unit(d, storage, g_units[i]);
	}
	int bad = 0, maxd = 0;
	for (size_t i = 0; i < n; i++) {
		uint32_t a = full[i], b = rt->pix[i];
		if (a == b) continue;
		bad++;
		for (int s = 0; s < 24; s += 8) maxd = MAX(maxd, ABS((int)((a >> s) & 255) - (int)((b >> s) & 255)));
	}
	frames++;
	if (bad) {
		bad_frames++;
		if (bad_frames <= 40 || bad_frames % 100 == 0) fprintf(stderr, "pt: dirtycheck frame %u: %d pixels differ, largest difference %d\n", frames, bad, maxd);
	}
	if (frames % 300 == 0) fprintf(stderr, "pt: dirtycheck %u frames checked, %u with any difference\n", frames, bad_frames);
}

/* the viewport is complete: find the tiles that changed and draw them */
static void _flush(RasterizerStorageSW *storage) {
	SWRenderTarget *rt = g_rec_rt;
	if (!rt) return;
	g_rec_rt = NULL;
	uint64_t t_start = OS::get_singleton()->get_ticks_usec();
	g_flush_no++;
	int w = rt->width, h = rt->height;
	int tiles_x = MIN((w + SW_TILE - 1) / SW_TILE, SW_TILES), tiles_y = MIN((h + SW_TILE - 1) / SW_TILE, SW_TILES);
	bool full = g_full_redraw || !g_rec_cleared || !g_prev_valid || rt != g_prev_rt || w != g_prev_w || h != g_prev_h || g_rec_clear_px != g_prev_clear_px || w > SW_TILE * SW_TILES || h > SW_TILE * SW_TILES;

	static uint32_t now[SW_TILES * SW_TILES];
	for (int ty = 0; ty < tiles_y; ty++)
		for (int tx = 0; tx < tiles_x; tx++) now[ty * SW_TILES + tx] = 0;
	for (uint32_t i = 0; i < g_units.size(); i++) {
		const SWUnit &u = g_units[i];
		for (int ty = u.ty0; ty <= u.ty1; ty++) {
			uint64_t columns = _columns(u, ty);
			for (int tx = u.tx0; tx <= u.tx1; tx++)
				if (columns & ((uint64_t)1 << tx)) now[ty * SW_TILES + tx] = _mix(now[ty * SW_TILES + tx], u.hash);
		}
	}
	static uint64_t dirty[SW_TILES];
	for (int ty = 0; ty < tiles_y; ty++) {
		uint64_t m = 0;
		for (int tx = 0; tx < tiles_x; tx++) {
			if (full || now[ty * SW_TILES + tx] != g_tile_hash[ty * SW_TILES + tx]) m |= (uint64_t)1 << tx;
			g_tile_hash[ty * SW_TILES + tx] = now[ty * SW_TILES + tx];
		}
		dirty[ty] = m;
	}
	// One row of tiles per frame is redrawn even if nothing changed: this device's FPU now and then gives a wrong result,
	// and a kept tile would otherwise keep such a glitch. The whole screen is renewed every tiles_y frames.
	if (!g_dirty_check) dirty[g_flush_no % tiles_y] |= (((uint64_t)2 << (tiles_x - 1)) - 1);
	for (uint32_t i = 0; i < g_units.size(); i++) {
		const SWUnit &u = g_units[i];
		if (u.kind == SW_UNIT_COMMAND) continue;
		for (int ty = u.ty0; ty <= u.ty1; ty++) dirty[ty] |= _columns(u, ty);
	}

	// rectangles: runs of changed tiles per row, joined with the same run in the row above
	g_dirty_rects.clear();
	if (full) {
		SWClip all = { 0, 0, w, h };
		g_dirty_rects.push_back(all);
	} else {
		for (int ty = 0; ty < tiles_y; ty++) {
			int tx = 0;
			while (tx < tiles_x) {
				if (!(dirty[ty] & ((uint64_t)1 << tx))) {
					tx++;
					continue;
				}
				int first = tx;
				while (tx < tiles_x && (dirty[ty] & ((uint64_t)1 << tx))) tx++;
				SWClip r = { first * SW_TILE, ty * SW_TILE, MIN(tx * SW_TILE, w), MIN((ty + 1) * SW_TILE, h) };
				bool joined = false;
				for (int k = (int)g_dirty_rects.size() - 1; k >= 0 && !joined; k--) {
					SWClip &o = g_dirty_rects[k];
					if (o.y1 == r.y0 && o.x0 == r.x0 && o.x1 == r.x1) {
						o.y1 = r.y1;
						joined = true;
					}
				}
				if (!joined) g_dirty_rects.push_back(r);
			}
		}
	}

	Draw d;
	d.pix = rt->pix;
	d.w = w;
	d.h = h;
	d.transparent = rt->transparent;
	d.tex = NULL;
	d.tpx = NULL;
	d.tw = d.th = 0;
	d.wrap = false;

	for (uint32_t k = 0; k < g_dirty_rects.size(); k++) {
		const SWClip &r = g_dirty_rects[k];
		if (g_rec_cleared) _fill(rt->pix, w, r, g_rec_clear_px);
		g_perf_dirty_px += (uint64_t)(r.x1 - r.x0) * (r.y1 - r.y0);
		g_blit_rects.push_back(r);
	}
	g_perf_total_px += (uint64_t)w * h;

	for (uint32_t i = 0; i < g_units.size(); i++) {
		const SWUnit &u = g_units[i];
		bool touched = full;
		for (int ty = u.ty0; ty <= u.ty1 && !touched; ty++) touched = (dirty[ty] & _columns(u, ty)) != 0;
		if (!touched) continue;
		if (u.kind == SW_UNIT_SCREEN_EFFECT) {
			d.clip = u.clip; // once: everything it reads and writes has been redrawn up to here
			_draw_unit(d, storage, u);
			continue;
		}
		if (u.kind == SW_UNIT_COMMAND && _only_triangles(u.cmd)) {
			// once as well: repeating a large shape's setup for every changed rectangle costs more than the pixels
			d.clip = u.box;
			d.mask = full ? NULL : dirty;
			_draw_unit(d, storage, u);
			d.mask = NULL;
			continue;
		}
		for (uint32_t k = 0; k < g_dirty_rects.size(); k++) {
			const SWClip &r = g_dirty_rects[k];
			d.clip.x0 = MAX(u.box.x0, r.x0);
			d.clip.y0 = MAX(u.box.y0, r.y0);
			d.clip.x1 = MIN(u.box.x1, r.x1);
			d.clip.y1 = MIN(u.box.y1, r.y1);
			if (d.clip.x0 < d.clip.x1 && d.clip.y0 < d.clip.y1) _draw_unit(d, storage, u);
		}
	}
	if (g_dirty_check && g_rec_cleared) _dirty_check(d, storage, rt);

	g_prev_rt = rt;
	g_prev_w = w;
	g_prev_h = h;
	g_prev_clear_px = g_rec_clear_px;
	g_prev_valid = g_rec_cleared;
	g_rec_cleared = false;
	g_units.clear();
	g_spans.clear();
	g_lights.clear();
	g_perf.render_us += OS::get_singleton()->get_ticks_usec() - t_start;
	g_perf.renders++;
}

void RasterizerSW::take_perf(uint64_t &r_render_us, uint32_t &r_renders, uint64_t &r_blit_us, uint32_t &r_blits) {
	if (r_renders == 0xdeadbeef) {}
	if (g_perf.renders && (getenv("PT_PERF") || getenv("PT_MEMLOG"))) {
		fprintf(stderr, "pt: draw/frame: items-cmds line %u rect %u nine %u prim %u poly %u mm %u | rect-path %llu rects %llu px | tri-path %llu tris %llu bbox-px\n", g_perf.cmds[0] / g_perf.renders, g_perf.cmds[2] / g_perf.renders, g_perf.cmds[3] / g_perf.renders, g_perf.cmds[4] / g_perf.renders, g_perf.cmds[5] / g_perf.renders, g_perf.cmds[7] / g_perf.renders, (unsigned long long)(g_perf.rect_n / g_perf.renders), (unsigned long long)(g_perf.rect_px / g_perf.renders), (unsigned long long)(g_perf.tri_n / g_perf.renders), (unsigned long long)(g_perf.tri_px / g_perf.renders));
		fprintf(stderr, "pt: draw/paths: solid %llu copy %llu general %llu (of which exact 3x minify %llu, opaque fast %llu) px/frame\n", (unsigned long long)(g_perf.px_solid / g_perf.renders), (unsigned long long)(g_perf.px_copy / g_perf.renders), (unsigned long long)(g_perf.px_gen / g_perf.renders), (unsigned long long)(g_perf.px_gen_k3 / g_perf.renders), (unsigned long long)(g_perf.px_fast / g_perf.renders));
		fprintf(stderr, "pt: draw/call: items %u (culled %u) rejected-rects %u | texture conversions %u = %llu us | rect fills %llu us | triangles %llu us | %u frames, redrawn %u%% of the pixels\n", g_perf.items / g_perf.renders, g_perf.items_culled / g_perf.renders, g_perf.rejected / g_perf.renders, g_perf_tex_n, (unsigned long long)g_perf_tex_us, (unsigned long long)g_perf.rect_us, (unsigned long long)g_perf.tri_us, g_perf.renders, (unsigned)(g_perf_total_px ? g_perf_dirty_px * 100 / g_perf_total_px : 0));
	}
	memset(g_perf.cmds, 0, sizeof(g_perf.cmds));
	g_perf.rect_us = g_perf.tri_us = 0;
	g_perf_dirty_px = g_perf_total_px = 0;
	g_perf.items = g_perf.items_culled = g_perf.rejected = 0;
	g_perf_tex_us = 0;
	g_perf_tex_n = 0;
	g_perf.rect_px = g_perf.tri_px = g_perf.rect_n = g_perf.tri_n = 0;
	g_perf.px_solid = g_perf.px_copy = g_perf.px_gen = g_perf.px_gen_k3 = g_perf.px_fast = 0;
	r_render_us = g_perf.render_us;
	r_renders = g_perf.renders;
	r_blit_us = g_perf.blit_us;
	r_blits = g_perf.blits;
	g_perf.render_us = g_perf.blit_us = 0;
	g_perf.renders = g_perf.blits = 0;
}

RasterizerCanvasSW::RasterizerCanvasSW() {
	storage = NULL;
	state = memnew(State);
	state->rt = NULL;
	g_state = state;
}

RasterizerCanvasSW::~RasterizerCanvasSW() {
	memdelete(state);
}

/* ------------------------------------------------------------------ */
/* rasterizer: frame handling                                           */
/* ------------------------------------------------------------------ */

#define SW_FRAME_MAX_W 640
#define SW_FRAME_MAX_H 480

static uint16_t g_frame[SW_FRAME_MAX_W * SW_FRAME_MAX_H];
static int g_fw = 640, g_fh = 480; // size of the frame handed to the display driver
static int g_screen_w = 480, g_screen_h = 432;
static int g_off_x = 80, g_off_y = 24;
static bool g_frame_dirty = false;
static bool g_blit_all = true; // the frame buffer does not hold the last picture: copy everything
static uint64_t g_frame_no = 0;

void RasterizerSW::set_screen_size(int p_w, int p_h, int p_frame_w, int p_frame_h) {
	g_fw = CLAMP(p_frame_w, 16, SW_FRAME_MAX_W);
	g_fh = CLAMP(p_frame_h, 16, SW_FRAME_MAX_H);
	g_screen_w = MIN(p_w, g_fw);
	g_screen_h = MIN(p_h, g_fh);
	g_off_x = (g_fw - g_screen_w) / 2;
	g_off_y = (g_fh - g_screen_h) / 2;
	memset(g_frame, 0, sizeof(g_frame));
	g_blit_all = true;
}

const uint16_t *RasterizerSW::get_frame(int &r_w, int &r_h) {
	r_w = g_fw;
	r_h = g_fh;
	return g_frame;
}

static _FORCE_INLINE_ uint16_t _rgb565(uint32_t px) {
	return (uint16_t)(((PX_R(px) >> 3) << 11) | ((PX_G(px) >> 2) << 5) | (PX_B(px) >> 3));
}

static void _save_shot(const String &p_path) {
	PoolVector<uint8_t> data;
	data.resize(g_fw * g_fh * 3);
	{
		PoolVector<uint8_t>::Write w = data.write();
		for (int i = 0; i < g_fw * g_fh; i++) {
			uint16_t p = g_frame[i];
			w[i * 3 + 0] = ((p >> 11) & 31) * 255 / 31;
			w[i * 3 + 1] = ((p >> 5) & 63) * 255 / 63;
			w[i * 3 + 2] = (p & 31) * 255 / 31;
		}
	}
	Ref<Image> img;
	img.instance();
	img->create(g_fw, g_fh, false, Image::FORMAT_RGB8, data);
	img->save_png(p_path);
}

void RasterizerSW::frame_presented() {
	g_frame_no++;
	static bool parsed = false;
	static String dir;
	static Vector<String> frames;
	static Set<uint64_t> shot_done;
	if (!parsed) {
		parsed = true;
		if (OS::get_singleton()->has_environment("PT_SHOTS")) {
			dir = OS::get_singleton()->get_environment("PT_SHOTS");
			frames = OS::get_singleton()->get_environment("PT_SHOT_FRAMES").split(",");
		}
	}
	if (dir != "") {
		for (int i = 0; i < frames.size(); i++) {
			uint64_t ms = (uint64_t)frames[i].to_int();
			if (ms <= OS::get_singleton()->get_ticks_msec() && !shot_done.has(ms)) {
				shot_done.insert(ms);
				_save_shot(dir.plus_file("t" + itos(ms) + ".png"));
			}
		}
	}
}

RasterizerSW::RasterizerSW() {
	canvas.storage = &storage;
}

RasterizerSW::~RasterizerSW() {
}

void RasterizerSW::initialize() {
	print_line("Software 2D rasterizer (no GL)");
	g_perf_on = getenv("PT_PERF") || getenv("PT_MEMLOG");
	g_full_redraw = getenv("PT_FULLREDRAW") != NULL;
	g_dirty_check = getenv("PT_DIRTYCHECK") != NULL;
	if (getenv("PT_SELFTEST")) {
		_selftest_triangles();
		_selftest_rects();
	}
}

void RasterizerSW::set_current_render_target(RID p_render_target) {
	SWRenderTarget *next = storage.sw_rt_owner.getornull(p_render_target);
	if (g_rec_rt && g_rec_rt != next) _flush(&storage);
	canvas.state->rt = next;
}

/* the clear is done by _flush, for the tiles that are redrawn */
void RasterizerSW::clear_render_target(const Color &p_color) {
	SWRenderTarget *rt = canvas.state->rt;
	if (!rt || !rt->pix) return;
	g_rec_rt = rt;
	g_rec_cleared = true;
	g_rec_clear_px = PX_MAKE(_clamp255(p_color.r), _clamp255(p_color.g), _clamp255(p_color.b), _clamp255(p_color.a));
}

/* copy an area of the target to the frame at an integer zoom k */
static void _blit_area(const SWRenderTarget *rt, const SWClip &a, int k, int fx_base, int fy_base) {
	int n = a.x1 - a.x0;
	for (int sy = a.y0; sy < a.y1; sy++) {
		uint16_t *first = g_frame + (size_t)(fy_base + sy * k) * g_fw + fx_base + a.x0 * k;
		uint16_t *drow = first;
		const uint32_t *srow = rt->pix + (size_t)sy * rt->width + a.x0;
		if (k == 1) {
			int left = n;
			if (((uintptr_t)drow & 2) && left) {
				*drow++ = _rgb565(*srow++);
				left--;
			}
			uint32_t *pair = (uint32_t *)drow; // two pixels per write (little endian)
			// up to a 32-byte line of the frame (16 pixels), then whole lines: prepared for store, the source read ahead
			for (; left >= 2 && ((uintptr_t)pair & 31); left -= 2, srow += 2) *pair++ = (uint32_t)_rgb565(srow[0]) | ((uint32_t)_rgb565(srow[1]) << 16);
			for (; left >= 16; left -= 16, srow += 16, pair += 8) {
				if (left >= 80) SW_PREP(pair + 32); // that line holds the pixels 64..79 ahead: all of them must lie inside this span
				SW_PFR(srow + 32);
				SW_PFR(srow + 40);
				SW_PFR(srow + 48);
				SW_PFR(srow + 56);
				pair[0] = (uint32_t)_rgb565(srow[0]) | ((uint32_t)_rgb565(srow[1]) << 16);
				pair[1] = (uint32_t)_rgb565(srow[2]) | ((uint32_t)_rgb565(srow[3]) << 16);
				pair[2] = (uint32_t)_rgb565(srow[4]) | ((uint32_t)_rgb565(srow[5]) << 16);
				pair[3] = (uint32_t)_rgb565(srow[6]) | ((uint32_t)_rgb565(srow[7]) << 16);
				pair[4] = (uint32_t)_rgb565(srow[8]) | ((uint32_t)_rgb565(srow[9]) << 16);
				pair[5] = (uint32_t)_rgb565(srow[10]) | ((uint32_t)_rgb565(srow[11]) << 16);
				pair[6] = (uint32_t)_rgb565(srow[12]) | ((uint32_t)_rgb565(srow[13]) << 16);
				pair[7] = (uint32_t)_rgb565(srow[14]) | ((uint32_t)_rgb565(srow[15]) << 16);
			}
			for (; left >= 2; left -= 2, srow += 2) *pair++ = (uint32_t)_rgb565(srow[0]) | ((uint32_t)_rgb565(srow[1]) << 16);
			if (left) *(uint16_t *)pair = _rgb565(*srow);
			continue;
		}
		for (int sx = 0; sx < n; sx++) {
			uint16_t v = _rgb565(srow[sx]);
			for (int j = 0; j < k; j++) *drow++ = v;
		}
		for (int j = 1; j < k; j++) memcpy(first + (size_t)j * g_fw, first, (size_t)n * k * 2);
	}
}

void RasterizerSW::blit_render_target_to_screen(RID p_render_target, const Rect2 &p_screen_rect, int p_screen) {
	_flush(&storage);
	uint64_t t0 = OS::get_singleton()->get_ticks_usec();
	SWRenderTarget *rt = storage.sw_rt_owner.getornull(p_render_target);
	if (!rt || !rt->pix) return;
	int dx0 = (int)p_screen_rect.position.x, dy0 = (int)p_screen_rect.position.y;
	int dw = (int)p_screen_rect.size.x, dh = (int)p_screen_rect.size.y;
	if (dw <= 0 || dh <= 0) return;
	int sw = rt->width, sh = rt->height;
	bool integer = (dw % sw == 0) && (dh % sh == 0) && (dw / sw == dh / sh);
	int fx_base = dx0 + g_off_x, fy_base = dy0 + g_off_y;
	static SWRenderTarget *last_rt = NULL;
	static int last_x = 0, last_y = 0, last_w = 0, last_h = 0;
	if (rt != last_rt || fx_base != last_x || fy_base != last_y || dw != last_w || dh != last_h) g_blit_all = true;
	last_rt = rt;
	last_x = fx_base;
	last_y = fy_base;
	last_w = dw;
	last_h = dh;
	if (integer && fx_base >= 0 && fx_base + dw <= g_fw && fy_base >= 0 && fy_base + dh <= g_fh) {
		int k = dw / sw;
		if (g_blit_all) {
			SWClip all = { 0, 0, sw, sh };
			_blit_area(rt, all, k, fx_base, fy_base);
		} else {
			for (uint32_t i = 0; i < g_blit_rects.size(); i++) _blit_area(rt, g_blit_rects[i], k, fx_base, fy_base);
		}
		g_blit_all = false;
	} else {
		static Vector<int> xmap_v;
		if (xmap_v.size() < dw) xmap_v.resize(dw);
		int *xmap = xmap_v.ptrw();
		for (int x = 0; x < dw; x++) xmap[x] = x * sw / dw;
		int prev_sy = -1;
		uint16_t *prev_row = NULL;
		for (int y = 0; y < dh; y++) {
			int sy = y * sh / dh;
			int fy = y + fy_base;
			if (fy < 0 || fy >= g_fh) continue;
			uint16_t *drow = g_frame + (size_t)fy * g_fw;
			int fx0 = MAX(0, fx_base), fx1 = MIN(g_fw, fx_base + dw);
			if (fx1 <= fx0) continue;
			if (sy == prev_sy && prev_row) {
				memcpy(drow + fx0, prev_row + fx0, (size_t)(fx1 - fx0) * 2);
			} else {
				const uint32_t *srow = rt->pix + (size_t)sy * sw;
				for (int fx = fx0; fx < fx1; fx++) drow[fx] = _rgb565(srow[xmap[fx - fx_base]]);
				prev_sy = sy;
				prev_row = drow;
			}
		}
	}
	g_blit_rects.clear();
	g_frame_dirty = true;
	g_perf.blit_us += OS::get_singleton()->get_ticks_usec() - t0;
	g_perf.blits++;
}

void RasterizerSW::end_frame(bool p_swap_buffers) {
	if (p_swap_buffers && g_frame_dirty) {
		g_frame_dirty = false;
		OS::get_singleton()->swap_buffers();
	}
}

void RasterizerSW::set_boot_image(const Ref<Image> &p_image, const Color &p_color, bool p_scale, bool p_use_filter) {
	// clear the window area to the boot colour, draw the logo centred (nearest scaled), present
	uint16_t bg = _rgb565(PX_MAKE(_clamp255(p_color.r), _clamp255(p_color.g), _clamp255(p_color.b), 255));
	for (int y = 0; y < g_screen_h; y++) {
		for (int x = 0; x < g_screen_w; x++) {
			g_frame[(size_t)(y + g_off_y) * g_fw + x + g_off_x] = bg;
		}
	}
	if (p_image.is_valid() && p_image->get_width() > 0 && p_image->get_height() > 0) {
		Ref<Image> img = p_image->duplicate();
		if (img->is_compressed()) img->decompress();
		img->convert(Image::FORMAT_RGBA8);
		int iw = img->get_width(), ih = img->get_height();
		int sc = 1;
		if (p_scale) sc = MAX(1, MIN(g_screen_w / iw, g_screen_h / ih));
		int ow = iw * sc, oh = ih * sc;
		int ox = (g_screen_w - ow) / 2, oy = (g_screen_h - oh) / 2;
		PoolVector<uint8_t> data = img->get_data();
		PoolVector<uint8_t>::Read r = data.read();
		const uint32_t *px = (const uint32_t *)r.ptr();
		for (int y = 0; y < oh; y++) {
			int fy = y + oy + g_off_y;
			if (fy < 0 || fy >= g_fh) continue;
			for (int x = 0; x < ow; x++) {
				int fx = x + ox + g_off_x;
				if (fx < 0 || fx >= g_fw) continue;
				uint32_t s = px[(y / sc) * iw + (x / sc)];
				uint16_t d = g_frame[(size_t)fy * g_fw + fx];
				int a = PX_A(s);
				int dr = ((d >> 11) & 31) * 255 / 31, dg = ((d >> 5) & 63) * 255 / 63, db = (d & 31) * 255 / 31;
				int rr = dr + ((int)PX_R(s) - dr) * a / 255, gg = dg + ((int)PX_G(s) - dg) * a / 255, bb = db + ((int)PX_B(s) - db) * a / 255;
				g_frame[(size_t)fy * g_fw + fx] = _rgb565(PX_MAKE(rr, gg, bb, 255));
			}
		}
	}
	g_frame_dirty = false;
	g_blit_all = true;
	OS::get_singleton()->swap_buffers();
}
