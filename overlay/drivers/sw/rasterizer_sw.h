/* Software 2D rasterizer for Godot 3.3.4 (no GL): enough of the canvas to run
 * 2D games on devices without a GPU. Textures stay in memory as RGBA8, render
 * targets are RGBA8 buffers, canvas items are drawn with nearest sampling and
 * the same pixel-snapping rule as the GLES2 backend (vertex = floor(v + 0.5)).
 * Lights only work on "light only" items (the usual way to build a mask or wipe effect): MIX lights, no shadows.
 * Only the screen tiles whose content changed since the last frame are redrawn.
 * Not supported: 3D, lighting of normal items, shadows, running shaders, filtering, skeletons. */
#ifndef RASTERIZER_SW_H
#define RASTERIZER_SW_H

#include "drivers/dummy/rasterizer_dummy.h"

struct SWTexture;
struct SWRenderTarget;

struct SWMeshSurface {
	int vertex_count;
	Vector<Vector2> vertices;
	Vector<Vector2> uvs;
	Vector<Color> colors;
	Vector<int> indices;
};

struct SWMesh : public RID_Data {
	Vector<SWMeshSurface> surfaces;
	Rect2 bounds;
};

struct SWMultiMesh : public RID_Data {
	RID mesh;
	int instances;
	int visible;
	bool color_8bit;
	bool has_color;
	bool has_custom;
	VS::MultimeshTransformFormat xform_format;
	Vector<Transform2D> xforms;
	Vector<Color> colors;
};

/* Shaders are not run. What the canvas needs to know about a material is read from its shader code. */
enum {
	SW_SHADER_LIGHT_ONLY = 1, // "render_mode light_only": the item is only visible where a 2D light reaches it
	SW_SHADER_READS_SCREEN = 2, // a SCREEN_TEXTURE effect: never drawn as a plain sprite, see sw_screen_effects.h
};

struct SWShader : public RID_Data {
	String code;
	int kind;
	SWShader() { kind = 0; }
};

struct SWMaterial : public RID_Data {
	RID shader;
	Map<StringName, Variant> params;
};

class RasterizerStorageSW : public RasterizerStorageDummy {
public:
	mutable RID_Owner<SWTexture> sw_texture_owner;
	mutable RID_Owner<SWRenderTarget> sw_rt_owner;
	mutable RID_Owner<SWMesh> sw_mesh_owner;
	mutable RID_Owner<SWMultiMesh> sw_multimesh_owner;
	mutable RID_Owner<SWShader> sw_shader_owner;
	mutable RID_Owner<SWMaterial> sw_material_owner;

	/* SHADER / MATERIAL API */
	RID shader_create();
	void shader_set_code(RID p_shader, const String &p_code);
	String shader_get_code(RID p_shader) const;
	RID material_create();
	void material_set_shader(RID p_material, RID p_shader);
	RID material_get_shader(RID p_material) const;
	void material_set_param(RID p_material, const StringName &p_param, const Variant &p_value);
	Variant material_get_param(RID p_material, const StringName &p_param) const;
	int material_kind(RID p_material) const; // SW_SHADER_* bits

	/* TEXTURE API */
	RID texture_create();
	void texture_allocate(RID p_texture, int p_width, int p_height, int p_depth_3d, Image::Format p_format, VisualServer::TextureType p_type = VS::TEXTURE_TYPE_2D, uint32_t p_flags = VS::TEXTURE_FLAGS_DEFAULT);
	void texture_set_data(RID p_texture, const Ref<Image> &p_image, int p_level);
	void texture_set_data_partial(RID p_texture, const Ref<Image> &p_image, int src_x, int src_y, int src_w, int src_h, int dst_x, int dst_y, int p_dst_mip, int p_level);
	Ref<Image> texture_get_data(RID p_texture, int p_level) const;
	void texture_set_flags(RID p_texture, uint32_t p_flags);
	uint32_t texture_get_flags(RID p_texture) const;
	Image::Format texture_get_format(RID p_texture) const;
	uint32_t texture_get_width(RID p_texture) const;
	uint32_t texture_get_height(RID p_texture) const;
	void texture_set_path(RID p_texture, const String &p_path);
	String texture_get_path(RID p_texture) const;
	void texture_set_size_override(RID p_texture, int p_width, int p_height, int p_depth_3d);
	Size2 texture_size_with_proxy(RID p_texture) const;

	/* MESH API (2D surfaces only; CPUParticles2D draws through a multimesh of quads) */
	RID mesh_create();
	void mesh_add_surface(RID p_mesh, uint32_t p_format, VS::PrimitiveType p_primitive, const PoolVector<uint8_t> &p_array, int p_vertex_count, const PoolVector<uint8_t> &p_index_array, int p_index_count, const AABB &p_aabb, const Vector<PoolVector<uint8_t> > &p_blend_shapes = Vector<PoolVector<uint8_t> >(), const Vector<AABB> &p_bone_aabbs = Vector<AABB>());

	void mesh_clear(RID p_mesh);

	RID multimesh_create();
	void multimesh_allocate(RID p_multimesh, int p_instances, VS::MultimeshTransformFormat p_transform_format, VS::MultimeshColorFormat p_color_format, VS::MultimeshCustomDataFormat p_data = VS::MULTIMESH_CUSTOM_DATA_NONE);
	int multimesh_get_instance_count(RID p_multimesh) const;
	void multimesh_set_mesh(RID p_multimesh, RID p_mesh);
	void multimesh_instance_set_transform(RID p_multimesh, int p_index, const Transform &p_transform) {}
	void multimesh_instance_set_transform_2d(RID p_multimesh, int p_index, const Transform2D &p_transform);
	void multimesh_instance_set_color(RID p_multimesh, int p_index, const Color &p_color);
	void multimesh_instance_set_custom_data(RID p_multimesh, int p_index, const Color &p_color) {}
	RID multimesh_get_mesh(RID p_multimesh) const;
	Transform multimesh_instance_get_transform(RID p_multimesh, int p_index) const { return Transform(); }
	Transform2D multimesh_instance_get_transform_2d(RID p_multimesh, int p_index) const;
	Color multimesh_instance_get_color(RID p_multimesh, int p_index) const;
	Color multimesh_instance_get_custom_data(RID p_multimesh, int p_index) const { return Color(); }
	void multimesh_set_as_bulk_array(RID p_multimesh, const PoolVector<float> &p_array);
	void multimesh_set_visible_instances(RID p_multimesh, int p_visible);
	int multimesh_get_visible_instances(RID p_multimesh) const;
	AABB multimesh_get_aabb(RID p_multimesh) const;

	/* RENDER TARGET */
	RID render_target_create();
	void render_target_set_position(RID p_render_target, int p_x, int p_y);
	void render_target_set_size(RID p_render_target, int p_width, int p_height);
	RID render_target_get_texture(RID p_render_target) const;
	void render_target_set_flag(RID p_render_target, RenderTargetFlags p_flag, bool p_value);
	bool render_target_was_used(RID p_render_target);
	void render_target_clear_used(RID p_render_target);

	VS::InstanceType get_base_type(RID p_rid) const;
	bool free(RID p_rid);

	RasterizerStorageSW();
	~RasterizerStorageSW();
};

class RasterizerCanvasSW : public RasterizerCanvasDummy {
public:
	RasterizerStorageSW *storage;
	struct State;
	State *state;

	void canvas_render_items(Item *p_item_list, int p_z, const Color &p_modulate, Light *p_light, const Transform2D &p_base_transform);
	RasterizerCanvasSW();
	~RasterizerCanvasSW();
};

class RasterizerSW : public Rasterizer {
protected:
	RasterizerCanvasSW canvas;
	RasterizerStorageSW storage;
	RasterizerSceneDummy scene;

	Ref<Image> boot_image;

public:
	RasterizerStorage *get_storage() { return &storage; }
	RasterizerCanvas *get_canvas() { return &canvas; }
	RasterizerScene *get_scene() { return &scene; }

	void set_boot_image(const Ref<Image> &p_image, const Color &p_color, bool p_scale, bool p_use_filter = true);
	void set_shader_time_scale(float p_scale) {}

	void initialize();
	void begin_frame(double frame_step) {}
	void set_current_render_target(RID p_render_target);
	void restore_render_target(bool p_3d_was_drawn) {}
	void clear_render_target(const Color &p_color);
	void blit_render_target_to_screen(RID p_render_target, const Rect2 &p_screen_rect, int p_screen = 0);
	void output_lens_distorted_to_screen(RID p_render_target, const Rect2 &p_screen_rect, float p_k1, float p_k2, const Vector2 &p_eye_center, float p_oversample) {}
	void end_frame(bool p_swap_buffers);
	void finalize() {}

	static Error is_viable() { return OK; }
	static Rasterizer *_create_current() { return memnew(RasterizerSW); }
	static void make_current() { _create_func = _create_current; }

	virtual bool is_low_end() const { return true; }

	/* the frame the display driver takes: RGB565, always 640x480, the game window is centred in it */
	static void set_screen_size(int p_w, int p_h, int p_frame_w = 640, int p_frame_h = 480);
	static const uint16_t *get_frame(int &r_w, int &r_h);
	static void take_perf(uint64_t &r_render_us, uint32_t &r_renders, uint64_t &r_blit_us, uint32_t &r_blits); // since the last call
	static void frame_presented(); // called by the OS after it handed the frame on (screenshots hook)

	RasterizerSW();
	~RasterizerSW();
};

#endif // RASTERIZER_SW_H
