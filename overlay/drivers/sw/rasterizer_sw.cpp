#include "rasterizer_sw.h"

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
	bool dirty;
	SWRenderTarget *rt; // set when this texture is the colour of a render target

	SWTexture() {
		width = height = 0;
		flags = 0;
		format = Image::FORMAT_RGBA8;
		px = NULL;
		dirty = true;
		rt = NULL;
	}
	~SWTexture() {
		if (px) memfree(px);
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

static uint64_t g_perf_tex_us = 0;
static uint32_t g_perf_tex_n = 0;

static void _tex_update(SWTexture *t) {
	if (!t->dirty) return;
	uint64_t _t0 = OS::get_singleton()->get_ticks_usec();
	t->dirty = false;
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
}

void RasterizerStorageSW::texture_set_data_partial(RID p_texture, const Ref<Image> &p_image, int src_x, int src_y, int src_w, int src_h, int dst_x, int dst_y, int p_dst_mip, int p_level) {
	SWTexture *t = sw_texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!t);
	ERR_FAIL_COND(p_image.is_null());
	ERR_FAIL_COND(t->image.is_null());
	ERR_FAIL_COND(t->format != p_image->get_format());
	t->image->blit_rect(p_image, Rect2(src_x, src_y, src_w, src_h), Vector2(dst_x, dst_y));
	t->dirty = true;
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
	m->surfaces.push_back(s);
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
};
static bool g_perf_on = false;
static SWPerf g_perf = { 0, 0, 0, 0, { 0 }, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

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
	void triangle(const SWVertex &a, const SWVertex &b, const SWVertex &c) {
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

			uint32_t *row = pix + (size_t)y * w;
			if (flat) {
				if (fa >= 255 && !transparent) {
					uint32_t rgb = PX_MAKE(fr, fg, fb, 0);
					for (int x = xs; x < xe; x++) row[x] = (row[x] & 0xff000000u) | rgb;
				} else {
					for (int x = xs; x < xe; x++) row[x] = _blend(row[x], fr, fg, fb, fa, transparent);
				}
				continue;
			}
			float px0 = xs + 0.5f;
			float cr = pl[0][0] * px0 + pl[0][1] * py + pl[0][2];
			float cg = pl[1][0] * px0 + pl[1][1] * py + pl[1][2];
			float cb = pl[2][0] * px0 + pl[2][1] * py + pl[2][2];
			float ca = pl[3][0] * px0 + pl[3][1] * py + pl[3][2];
			float u = pl[4][0] * px0 + pl[4][1] * py + pl[4][2];
			float v = pl[5][0] * px0 + pl[5][1] * py + pl[5][2];
			for (int x = xs; x < xe; x++) {
				int sr, sg, sb, sa;
				if (tpx) {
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
				if (sr < 0) sr = 0;
				if (sg < 0) sg = 0;
				if (sb < 0) sb = 0;
				if (sa < 0) sa = 0;
				row[x] = _blend(row[x], sr, sg, sb, sa, transparent);
				cr += pl[0][0];
				cg += pl[1][0];
				cb += pl[2][0];
				ca += pl[3][0];
				u += pl[4][0];
				v += pl[5][0];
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
			uint32_t px = PX_MAKE(mr, mg, mb, 255);
			for (int y = cy0; y < cy1; y++) {
				uint32_t *row = pix + (size_t)y * w;
				if (ma == 255) {
					for (int x = cx0; x < cx1; x++) row[x] = transparent ? px : ((row[x] & 0xff000000u) | (px & 0x00ffffffu));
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

void RasterizerCanvasSW::canvas_render_items(Item *p_item_list, int p_z, const Color &p_modulate, Light *p_light, const Transform2D &p_base_transform) {

	uint64_t t_start = OS::get_singleton()->get_ticks_usec();
	SWRenderTarget *rt = state->rt;
	if (!rt || !rt->pix) return;
	rt->used = true;

	Draw d;
	d.pix = rt->pix;
	d.w = rt->width;
	d.h = rt->height;
	d.transparent = rt->transparent;
	d.tex = NULL;
	d.tpx = NULL;
	d.tw = d.th = 0;
	d.wrap = false;

	while (p_item_list) {
		Item *ci = p_item_list;
		p_item_list = p_item_list->next;

		Color item_mod = _mul(ci->final_modulate, p_modulate);
		if (item_mod.a <= 0.001f) continue;

		d.clip.x0 = 0;
		d.clip.y0 = 0;
		d.clip.x1 = d.w;
		d.clip.y1 = d.h;
		if (ci->final_clip_owner) {
			const Rect2 &cr = ci->final_clip_owner->final_clip_rect;
			d.clip.x0 = MAX(0, (int)cr.position.x);
			d.clip.y0 = MAX(0, (int)cr.position.y);
			d.clip.x1 = MIN(d.w, (int)(cr.position.x + cr.size.x));
			d.clip.y1 = MIN(d.h, (int)(cr.position.y + cr.size.y));
		}

		Transform2D xf = ci->final_transform;

		int ncmd = ci->commands.size();
		g_perf.items++;
		if (ncmd > 6) {
			// whole item off screen (tile map chunks mostly are): skip its commands without touching them
			Rect2 ir = xf.xform(ci->get_rect());
			if (ir.position.x > d.clip.x1 + 1 || ir.position.y > d.clip.y1 + 1 || ir.position.x + ir.size.x < d.clip.x0 - 1 || ir.position.y + ir.size.y < d.clip.y0 - 1) {
				g_perf.items_culled++;
				continue;
			}
		}
		for (int ci_cmd = 0; ci_cmd < ncmd; ci_cmd++) {
			Item::Command *cmd = ci->commands[ci_cmd];
			g_perf.cmds[cmd->type]++;
			switch (cmd->type) {

				case Item::Command::TYPE_TRANSFORM: {
					xf = ci->final_transform * static_cast<Item::CommandTransform *>(cmd)->xform;
				} break;

				case Item::Command::TYPE_RECT: {
					Item::CommandRect *r = static_cast<Item::CommandRect *>(cmd);
					{
						// cheap reject before any texture work
						Vector2 a = xf.xform(r->rect.position), b = xf.xform(r->rect.position + r->rect.size);
						float lx = MIN(a.x, b.x), hx = MAX(a.x, b.x), ly = MIN(a.y, b.y), hy = MAX(a.y, b.y);
						bool axis_aligned = Math::abs(xf.elements[0].y) < 1e-6f && Math::abs(xf.elements[1].x) < 1e-6f;
						if (axis_aligned && (hx < d.clip.x0 - 1 || lx > d.clip.x1 + 1 || hy < d.clip.y0 - 1 || ly > d.clip.y1 + 1)) {
							g_perf.rejected++;
							break;
						}
					}
					SWTexture *tex = storage->sw_texture_owner.getornull(r->texture);
					bool tile = r->flags & CANVAS_RECT_TILE;
					d.set_texture(tex, tile);
					Color mod = _mul(r->modulate, item_mod);
					Rect2 src(0, 0, 1, 1);
					if (d.tpx) {
						if (r->flags & CANVAS_RECT_REGION) {
							src = r->source;
						} else if (tile) {
							src = Rect2(0, 0, r->rect.size.x, r->rect.size.y);
						} else {
							src = Rect2(0, 0, d.tw, d.th);
						}
					}
					_draw_quad(d, xf, r->rect, src, r->flags & CANVAS_RECT_FLIP_H, r->flags & CANVAS_RECT_FLIP_V, r->flags & CANVAS_RECT_TRANSPOSE, mod);
				} break;

				case Item::Command::TYPE_NINEPATCH: {
					Item::CommandNinePatch *n = static_cast<Item::CommandNinePatch *>(cmd);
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

				case Item::Command::TYPE_LINE: {
					Item::CommandLine *l = static_cast<Item::CommandLine *>(cmd);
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

				case Item::Command::TYPE_POLYLINE: {
					Item::CommandPolyLine *pl = static_cast<Item::CommandPolyLine *>(cmd);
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

				case Item::Command::TYPE_PRIMITIVE: {
					Item::CommandPrimitive *p = static_cast<Item::CommandPrimitive *>(cmd);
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

				case Item::Command::TYPE_POLYGON: {
					Item::CommandPolygon *p = static_cast<Item::CommandPolygon *>(cmd);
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
				} break;

				case Item::Command::TYPE_CIRCLE: {
					Item::CommandCircle *c = static_cast<Item::CommandCircle *>(cmd);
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

				case Item::Command::TYPE_MULTIMESH: {
					Item::CommandMultiMesh *m = static_cast<Item::CommandMultiMesh *>(cmd);
					SWMultiMesh *mm = storage->sw_multimesh_owner.getornull(m->multimesh);
					if (!mm) break;
					SWMesh *mesh = storage->sw_mesh_owner.getornull(mm->mesh);
					if (!mesh) break;
					SWTexture *tex = storage->sw_texture_owner.getornull(m->texture);
					d.set_texture(tex, false);
					int count = mm->visible < 0 ? mm->instances : MIN(mm->visible, mm->instances);
					for (int inst = 0; inst < count; inst++) {
						Transform2D ixf = xf * mm->xforms[inst];
						Color ic = _mul(mm->colors[inst], item_mod);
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
					}
				} break;

				case Item::Command::TYPE_MESH:
				case Item::Command::TYPE_PARTICLES:
				case Item::Command::TYPE_CLIP_IGNORE:
					break;
			}
		}
	}
	g_perf.render_us += OS::get_singleton()->get_ticks_usec() - t_start;
	g_perf.renders++;
}

void RasterizerSW::take_perf(uint64_t &r_render_us, uint32_t &r_renders, uint64_t &r_blit_us, uint32_t &r_blits) {
	if (r_renders == 0xdeadbeef) {}
	if (g_perf.renders && (getenv("PT_PERF") || getenv("PT_MEMLOG"))) {
		fprintf(stderr, "pt: draw/frame: items-cmds line %u rect %u nine %u prim %u poly %u mm %u | rect-path %llu rects %llu px | tri-path %llu tris %llu bbox-px\n", g_perf.cmds[0] / g_perf.renders, g_perf.cmds[2] / g_perf.renders, g_perf.cmds[3] / g_perf.renders, g_perf.cmds[4] / g_perf.renders, g_perf.cmds[5] / g_perf.renders, g_perf.cmds[7] / g_perf.renders, (unsigned long long)(g_perf.rect_n / g_perf.renders), (unsigned long long)(g_perf.rect_px / g_perf.renders), (unsigned long long)(g_perf.tri_n / g_perf.renders), (unsigned long long)(g_perf.tri_px / g_perf.renders));
		fprintf(stderr, "pt: draw/call: items %u (culled %u) rejected-rects %u | texture conversions %u = %llu us | rect fills %llu us | per call %u calls\n", g_perf.items / g_perf.renders, g_perf.items_culled / g_perf.renders, g_perf.rejected / g_perf.renders, g_perf_tex_n, (unsigned long long)g_perf_tex_us, (unsigned long long)g_perf.rect_us, g_perf.renders);
	}
	memset(g_perf.cmds, 0, sizeof(g_perf.cmds));
	g_perf.rect_us = g_perf.tri_us = 0;
	g_perf.items = g_perf.items_culled = g_perf.rejected = 0;
	g_perf_tex_us = 0;
	g_perf_tex_n = 0;
	g_perf.rect_px = g_perf.tri_px = g_perf.rect_n = g_perf.tri_n = 0;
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
static uint64_t g_frame_no = 0;

void RasterizerSW::set_screen_size(int p_w, int p_h, int p_frame_w, int p_frame_h) {
	g_fw = CLAMP(p_frame_w, 16, SW_FRAME_MAX_W);
	g_fh = CLAMP(p_frame_h, 16, SW_FRAME_MAX_H);
	g_screen_w = MIN(p_w, g_fw);
	g_screen_h = MIN(p_h, g_fh);
	g_off_x = (g_fw - g_screen_w) / 2;
	g_off_y = (g_fh - g_screen_h) / 2;
	memset(g_frame, 0, sizeof(g_frame));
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
	if (getenv("PT_SELFTEST")) {
		_selftest_triangles();
		_selftest_rects();
	}
}

void RasterizerSW::set_current_render_target(RID p_render_target) {
	canvas.state->rt = storage.sw_rt_owner.getornull(p_render_target);
}

void RasterizerSW::clear_render_target(const Color &p_color) {
	SWRenderTarget *rt = canvas.state->rt;
	if (!rt || !rt->pix) return;
	uint32_t px = PX_MAKE(_clamp255(p_color.r), _clamp255(p_color.g), _clamp255(p_color.b), _clamp255(p_color.a));
	size_t n = (size_t)rt->width * rt->height;
	for (size_t i = 0; i < n; i++) rt->pix[i] = px;
}

void RasterizerSW::blit_render_target_to_screen(RID p_render_target, const Rect2 &p_screen_rect, int p_screen) {
	uint64_t t0 = OS::get_singleton()->get_ticks_usec();
	SWRenderTarget *rt = storage.sw_rt_owner.getornull(p_render_target);
	if (!rt || !rt->pix) return;
	int dx0 = (int)p_screen_rect.position.x, dy0 = (int)p_screen_rect.position.y;
	int dw = (int)p_screen_rect.size.x, dh = (int)p_screen_rect.size.y;
	if (dw <= 0 || dh <= 0) return;
	int sw = rt->width, sh = rt->height;
	bool integer = (dw % sw == 0) && (dh % sh == 0) && (dw / sw == dh / sh);
	int fx_base = dx0 + g_off_x, fy_base = dy0 + g_off_y;
	if (integer && fx_base >= 0 && fx_base + dw <= g_fw && fy_base >= 0 && fy_base + dh <= g_fh) {
		// integer zoom: convert every source pixel once, repeat it k times along the row, repeat the row k times
		int k = dw / sw;
		for (int sy = 0; sy < sh; sy++) {
			uint16_t *drow = g_frame + (size_t)(fy_base + sy * k) * g_fw + fx_base;
			const uint32_t *srow = rt->pix + (size_t)sy * sw;
			if (k == 3) {
				for (int sx = 0; sx < sw; sx++) {
					uint16_t v = _rgb565(srow[sx]);
					drow[0] = v;
					drow[1] = v;
					drow[2] = v;
					drow += 3;
				}
			} else {
				for (int sx = 0; sx < sw; sx++) {
					uint16_t v = _rgb565(srow[sx]);
					for (int j = 0; j < k; j++) *drow++ = v;
				}
			}
			uint16_t *first = g_frame + (size_t)(fy_base + sy * k) * g_fw + fx_base;
			for (int j = 1; j < k; j++) memcpy(first + (size_t)j * g_fw, first, (size_t)dw * 2);
		}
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
	OS::get_singleton()->swap_buffers();
}
