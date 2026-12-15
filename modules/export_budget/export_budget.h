/*************************************************************************/
/*  export_budget.h                                                      */
/*************************************************************************/

#ifndef EXPORT_BUDGET_H
#define EXPORT_BUDGET_H

#include "editor/editor_export.h"

// Cuts assets down at export so a game fits a small machine, for any
// platform, and lists every cut in a summary (printed, and written next to
// the export as <name>.budget.txt). Settings live under export/budget/ and
// take feature overrides like any project setting (export/budget/enabled.psp).
//
// - Textures above max_texture_size: mipmapped ones lose their top levels
//   (no resampling, VRAM compression kept), others are resized and
//   re-encoded the way they were imported. Their logical size stays the
//   original (the .stex custom size), so regions, nine-patch margins and
//   layouts don't change.
// - DynamicFonts (font files) become BitmapFonts with their characters
//   baked (DynamicFont.export_characters, else font_characters, else ASCII
//   and Latin-1), so no TTF data or FreeType is needed at run time.
// - Meshes in imported scenes are listed with a rough CPU memory estimate;
//   those above warn_mesh_vertices are flagged.
// - Scripts exported as text are pointed out (compiled skips parsing).
class EditorExportBudget : public EditorExportPlugin {
	GDCLASS(EditorExportBudget, EditorExportPlugin);

	struct TextureCut {
		String path;
		Size2i from;
		Size2i to;
		int bytes_from = 0;
		int bytes_to = 0;
		String how;
	};
	struct FontBake {
		String path;
		Vector<String> notes;
		int bytes_from = 0;
		int bytes_to = 0;
	};
	struct MeshInfo {
		String scene;
		String name;
		int vertices = 0;
		int blend_shapes = 0;
		bool skinned = false;
		uint64_t estimate = 0;
	};

	Set<String> features;
	bool enabled = false;
	int max_texture_size = 0;
	bool bake_fonts = false;
	String font_characters;
	int warn_mesh_vertices = 0;

	Vector<TextureCut> texture_cuts;
	Vector<String> texture_skips;
	int textures_seen = 0;
	Vector<FontBake> font_bakes;
	Vector<String> font_skips;
	Vector<MeshInfo> meshes;

	Variant _setting(const String &p_name, const Variant &p_default) const;
	bool _cut_texture(const String &p_source_path, Vector<uint8_t> &r_data);
	void _list_scene_meshes(const String &p_source_path);
	void _bake_font(const String &p_path);

protected:
	virtual void _export_begin(const Set<String> &p_features, bool p_debug, const String &p_path, int p_flags);
	virtual void _export_file(const String &p_path, const String &p_type, const Set<String> &p_features);

public:
	virtual bool _export_imported_file(const String &p_source_path, const String &p_imported_path, Vector<uint8_t> &r_data, const Set<String> &p_features);
	virtual void _export_finished(const Ref<EditorExportPreset> &p_preset, const String &p_path);

	static void register_settings();
};

#endif // EXPORT_BUDGET_H
