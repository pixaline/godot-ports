/*************************************************************************/
/*  export_budget.cpp                                                    */
/*************************************************************************/

#include "export_budget.h"

#include "core/io/config_file.h"
#include "core/io/marshalls.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/os/dir_access.h"
#include "core/os/file_access.h"
#include "core/project_settings.h"
#include "editor/editor_settings.h"
#include "editor/import/resource_importer_wav.h"
#include "scene/resources/audio_stream_sample.h"
#include "scene/resources/mesh_library.h"
#include "scene/resources/mesh.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/texture.h"

#include "modules/modules_enabled.gen.h" // For freetype.
#ifdef MODULE_FREETYPE_ENABLED
#include "scene/resources/dynamic_font.h"
#endif

static String _size_text(int64_t p_bytes) {
	if (p_bytes >= 1024 * 1024) {
		return String::num((double)p_bytes / (1024.0 * 1024.0), 2) + " MB";
	}
	return String::num((double)p_bytes / 1024.0, 1) + " KB";
}

void EditorExportBudget::register_settings() {
	GLOBAL_DEF("export/budget/enabled", false);
	GLOBAL_DEF("export/budget/max_texture_size", 0);
	ProjectSettings::get_singleton()->set_custom_property_info("export/budget/max_texture_size", PropertyInfo(Variant::INT, "export/budget/max_texture_size", PROPERTY_HINT_ENUM, "Off:0,128:128,256:256,512:512,1024:1024,2048:2048"));
	GLOBAL_DEF("export/budget/bake_dynamic_fonts", false);
	GLOBAL_DEF("export/budget/font_characters", "");
	ProjectSettings::get_singleton()->set_custom_property_info("export/budget/font_characters", PropertyInfo(Variant::STRING, "export/budget/font_characters", PROPERTY_HINT_MULTILINE_TEXT));
	GLOBAL_DEF("export/budget/warn_mesh_vertices", 0);
	ProjectSettings::get_singleton()->set_custom_property_info("export/budget/warn_mesh_vertices", PropertyInfo(Variant::INT, "export/budget/warn_mesh_vertices", PROPERTY_HINT_RANGE, "0,1000000,100"));
	GLOBAL_DEF("export/budget/audio_force_mono", false);
	GLOBAL_DEF("export/budget/audio_max_rate", 0);
	ProjectSettings::get_singleton()->set_custom_property_info("export/budget/audio_max_rate", PropertyInfo(Variant::INT, "export/budget/audio_max_rate", PROPERTY_HINT_ENUM, "Off:0,11025:11025,16000:16000,22050:22050,32000:32000,44100:44100"));
	GLOBAL_DEF("export/budget/audio_compress", false);
	GLOBAL_DEF("export/budget/strip_mesh_library_previews", false);
}

// A setting as this export sees it: the first "name.feature" override for
// one of the export's features, else the setting itself.
Variant EditorExportBudget::_setting(const String &p_name, const Variant &p_default) const {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	for (Set<String>::Element *E = features.front(); E; E = E->next()) {
		String name = p_name + "." + E->get();
		if (ps->has_setting(name)) {
			return ps->get(name);
		}
	}
	return ps->has_setting(p_name) ? ps->get(p_name) : p_default;
}

void EditorExportBudget::_export_begin(const Set<String> &p_features, bool p_debug, const String &p_path, int p_flags) {
	features = p_features;
	texture_cuts.clear();
	texture_skips.clear();
	textures_seen = 0;
	font_bakes.clear();
	font_skips.clear();
	meshes.clear();
	sample_cuts.clear();
	sample_skips.clear();
	samples_seen = 0;
	library_strips.clear();

	enabled = _setting("export/budget/enabled", false);
	max_texture_size = _setting("export/budget/max_texture_size", 0);
	bake_fonts = _setting("export/budget/bake_dynamic_fonts", false);
	font_characters = _setting("export/budget/font_characters", "");
	warn_mesh_vertices = _setting("export/budget/warn_mesh_vertices", 0);
	audio_force_mono = _setting("export/budget/audio_force_mono", false);
	audio_max_rate = _setting("export/budget/audio_max_rate", 0);
	audio_compress = _setting("export/budget/audio_compress", false);
	strip_mesh_library_previews = _setting("export/budget/strip_mesh_library_previews", false);
}

bool EditorExportBudget::_export_imported_file(const String &p_source_path, const String &p_imported_path, Vector<uint8_t> &r_data, const Set<String> &p_features) {
	if (!enabled) {
		return false;
	}
	String ext = p_imported_path.get_extension().to_lower();
	if (ext == "stex") {
		textures_seen++;
		return max_texture_size > 0 && _cut_texture(p_source_path, r_data);
	}
	if (ext == "sample") {
		samples_seen++;
		bool wanted = audio_force_mono || audio_max_rate > 0 || audio_compress;
		return wanted && _cut_sample(p_source_path, p_imported_path, r_data);
	}
	if (ext == "scn") {
		_list_scene_meshes(p_source_path);
	}
	return false;
}

// Imports the WAV again with the budget's options on top of its own (mono,
// rate cap, IMA-ADPCM), through the regular importer, so the result is what
// the editor would have made with those options.
bool EditorExportBudget::_cut_sample(const String &p_source_path, const String &p_imported_path, Vector<uint8_t> &r_data) {
	Ref<ConfigFile> import;
	import.instance();
	if (import->load(p_source_path + ".import") != OK || import->get_value("remap", "importer", "") != "wav") {
		return false;
	}
	Ref<ResourceImporterWAV> importer;
	importer.instance();
	List<ResourceImporter::ImportOption> options;
	importer->get_import_options(&options);
	Map<StringName, Variant> params;
	for (List<ResourceImporter::ImportOption>::Element *E = options.front(); E; E = E->next()) {
		params[E->get().option.name] = import->get_value("params", E->get().option.name, E->get().default_value);
	}

	Vector<String> how;
	if (audio_force_mono && !(bool)params["force/mono"]) {
		params["force/mono"] = true;
		how.push_back("mono");
	}
	if (audio_max_rate > 0 && (!(bool)params["force/max_rate"] || (int)params["force/max_rate_hz"] > audio_max_rate)) {
		params["force/max_rate"] = true;
		params["force/max_rate_hz"] = audio_max_rate;
		how.push_back(vformat("rate <= %d Hz", audio_max_rate));
	}
	if (audio_compress && (int)params["compress/mode"] != 1) {
		// IMA-ADPCM can't play ping-pong or backward loops (no seeking).
		Ref<AudioStreamSample> current = ResourceLoader::load(p_imported_path, "AudioStreamSample");
		if (current.is_valid() && (current->get_loop_mode() == AudioStreamSample::LOOP_PING_PONG || current->get_loop_mode() == AudioStreamSample::LOOP_BACKWARD)) {
			sample_skips.push_back(p_source_path + ": ping-pong/backward loop, not compressed");
		} else {
			params["compress/mode"] = 1;
			how.push_back("IMA-ADPCM");
		}
	}
	if (how.empty()) {
		return false;
	}

	String tmp = EditorSettings::get_singleton()->get_cache_dir().plus_file("export_budget_sample");
	Error err = importer->import(p_source_path, tmp, params, nullptr);
	Vector<uint8_t> data = FileAccess::get_file_as_array(tmp + ".sample");
	DirAccess::remove_file_or_error(tmp + ".sample");
	if (err != OK || data.size() == 0) {
		sample_skips.push_back(p_source_path + ": couldn't import again, not cut");
		return false;
	}
	if (data.size() >= r_data.size()) {
		return false; // already as small (rate below the cap, mono source)
	}
	SampleCut cut;
	cut.path = p_source_path;
	cut.bytes_from = r_data.size();
	cut.bytes_to = data.size();
	cut.how = String(", ").join(how);
	sample_cuts.push_back(cut);
	r_data = data;
	return true;
}

// Shrinks a StreamTexture file (.stex) to max_texture_size, keeping its
// logical size in the header's custom width/height.
bool EditorExportBudget::_cut_texture(const String &p_source_path, Vector<uint8_t> &r_data) {
	const int header_size = 20;
	if (r_data.size() < header_size + 4) {
		return false;
	}
	const uint8_t *d = r_data.ptr();
	if (d[0] != 'G' || d[1] != 'D' || d[2] != 'S' || d[3] != 'T') {
		return false;
	}
	int w = decode_uint16(d + 4);
	int w_custom = decode_uint16(d + 6);
	int h = decode_uint16(d + 8);
	int h_custom = decode_uint16(d + 10);
	uint32_t flags = decode_uint32(d + 12);
	uint32_t df = decode_uint32(d + 16);
	int cap = max_texture_size;
	if (w <= cap && h <= cap) {
		return false;
	}
	// Resized ones become power-of-two within the cap (like a renderer's own
	// resize; renderers without NPOT support would pad them otherwise). The
	// logical size restores the proportions.
	int fit_w = next_power_of_2(w);
	int fit_h = next_power_of_2(h);
	while (fit_w > cap || fit_h > cap) { // both halved: aspect kept
		fit_w = MAX(1, fit_w >> 1);
		fit_h = MAX(1, fit_h >> 1);
	}

	Vector<uint8_t> payload;
	int nw = w;
	int nh = h;
	String how;

	if (df & (StreamTexture::FORMAT_BIT_PNG | StreamTexture::FORMAT_BIT_WEBP)) {
		// Level count, then each level as (size, PNG/WebP data).
		uint32_t count = decode_uint32(d + header_size);
		Vector<int> offsets;
		Vector<int> sizes;
		int ofs = header_size + 4;
		for (uint32_t i = 0; i < count; i++) {
			ERR_FAIL_COND_V(ofs + 4 > r_data.size(), false);
			int size = decode_uint32(d + ofs);
			ERR_FAIL_COND_V(ofs + 4 + size > r_data.size(), false);
			offsets.push_back(ofs + 4);
			sizes.push_back(size);
			ofs += 4 + size;
		}
		int drop = 0;
		while (drop < (int)count - 1 && (MAX(w >> drop, 1) > cap || MAX(h >> drop, 1) > cap)) {
			drop++;
		}
		if (drop > 0 && MAX(w >> drop, 1) <= cap && MAX(h >> drop, 1) <= cap) {
			nw = MAX(w >> drop, 1);
			nh = MAX(h >> drop, 1);
			uint8_t buf[4];
			encode_uint32(count - drop, buf);
			for (int i = 0; i < 4; i++) {
				payload.push_back(buf[i]);
			}
			for (uint32_t i = drop; i < count; i++) {
				encode_uint32(sizes[i], buf);
				for (int j = 0; j < 4; j++) {
					payload.push_back(buf[j]);
				}
				int at = payload.size();
				payload.resize(at + sizes[i]);
				memcpy(payload.ptrw() + at, d + offsets[i], sizes[i]);
			}
			how = vformat("%d mip level(s) dropped", drop);
		} else if (count == 1) {
			bool png = df & StreamTexture::FORMAT_BIT_PNG;
			PoolVector<uint8_t> src;
			src.resize(sizes[0]);
			memcpy(src.write().ptr(), d + offsets[0], sizes[0]);
			Ref<Image> img = png ? Image::png_unpacker(src) : Image::webp_unpacker(src);
			if (img.is_null() || img->empty()) {
				texture_skips.push_back(p_source_path + ": couldn't decode, not cut");
				return false;
			}
			img->resize(fit_w, fit_h, Image::INTERPOLATE_CUBIC);
			nw = fit_w;
			nh = fit_h;
			// Encoded the way it was imported.
			Ref<ConfigFile> import;
			import.instance();
			bool lossy = false;
			float quality = 0.7f;
			if (import->load(p_source_path + ".import") == OK) {
				lossy = (int)import->get_value("params", "compress/mode", 0) == 1;
				quality = import->get_value("params", "compress/lossy_quality", 0.7f);
			}
			PoolVector<uint8_t> encoded;
			if (png) {
				encoded = Image::png_packer(img);
			} else if (lossy) {
				encoded = Image::webp_lossy_packer(img, quality);
			} else {
				encoded = Image::webp_lossless_packer(img);
			}
			if (encoded.size() == 0) {
				texture_skips.push_back(p_source_path + ": couldn't encode, not cut");
				return false;
			}
			uint8_t buf[4];
			encode_uint32(1, buf);
			for (int i = 0; i < 4; i++) {
				payload.push_back(buf[i]);
			}
			encode_uint32(encoded.size(), buf);
			for (int i = 0; i < 4; i++) {
				payload.push_back(buf[i]);
			}
			int at = payload.size();
			payload.resize(at + encoded.size());
			memcpy(payload.ptrw() + at, encoded.read().ptr(), encoded.size());
			how = String(png ? "resized, PNG" : (lossy ? "resized, lossy WebP" : "resized, lossless WebP"));
		} else {
			texture_skips.push_back(p_source_path + ": smallest mip level still above the cap, not cut");
			return false;
		}
	} else {
		Image::Format format = (Image::Format)(df & StreamTexture::FORMAT_MASK_IMAGE_FORMAT);
		bool mipmaps = df & StreamTexture::FORMAT_BIT_HAS_MIPMAPS;
		int total = Image::get_image_data_size(w, h, format, mipmaps);
		if (r_data.size() - header_size < total) {
			texture_skips.push_back(p_source_path + ": old .stex layout, reimport it to have it cut");
			return false;
		}
		const uint8_t *pixels = d + header_size;
		if (mipmaps) {
			int levels = Image::get_image_required_mipmaps(w, h, format) + 1;
			int drop = 0;
			while (drop < levels - 1 && (MAX(w >> drop, 1) > cap || MAX(h >> drop, 1) > cap)) {
				drop++;
			}
			nw = MAX(w >> drop, 1);
			nh = MAX(h >> drop, 1);
			int ofs = Image::get_image_mipmap_offset(w, h, format, drop);
			if (nw > cap || nh > cap || total - ofs != Image::get_image_data_size(nw, nh, format, true)) {
				texture_skips.push_back(p_source_path + ": mip chain doesn't split cleanly, not cut");
				return false;
			}
			payload.resize(total - ofs);
			memcpy(payload.ptrw(), pixels + ofs, total - ofs);
			how = vformat("%d mip level(s) dropped", drop);
		} else if ((format >= Image::FORMAT_L8 && format <= Image::FORMAT_RGBA8) || (format >= Image::FORMAT_RF && format <= Image::FORMAT_RGBAH)) {
			PoolVector<uint8_t> src;
			src.resize(total);
			memcpy(src.write().ptr(), pixels, total);
			Ref<Image> img;
			img.instance();
			img->create(w, h, false, format, src);
			img->resize(fit_w, fit_h, Image::INTERPOLATE_CUBIC);
			nw = fit_w;
			nh = fit_h;
			PoolVector<uint8_t> out = img->get_data();
			payload.resize(out.size());
			memcpy(payload.ptrw(), out.read().ptr(), out.size());
			how = "resized, uncompressed";
		} else {
			texture_skips.push_back(p_source_path + ": VRAM-compressed without mipmaps, not cut (import it with mipmaps or lossless)");
			return false;
		}
	}

	Vector<uint8_t> out;
	out.resize(header_size);
	uint8_t *o = out.ptrw();
	o[0] = 'G';
	o[1] = 'D';
	o[2] = 'S';
	o[3] = 'T';
	encode_uint16(nw, o + 4);
	encode_uint16(w_custom ? w_custom : w, o + 6); // logical size stays
	encode_uint16(nh, o + 8);
	encode_uint16(h_custom ? h_custom : h, o + 10);
	encode_uint32(flags, o + 12);
	encode_uint32(df, o + 16);
	out.append_array(payload);

	TextureCut cut;
	cut.path = p_source_path;
	cut.from = Size2i(w, h);
	cut.to = Size2i(nw, nh);
	cut.bytes_from = r_data.size();
	cut.bytes_to = out.size();
	cut.how = how;
	texture_cuts.push_back(cut);
	r_data = out;
	return true;
}

// Meshes of an imported scene, with a rough estimate of what a renderer
// without GPU skinning keeps on the CPU (GLFF): the arrays as stored, a
// decoded copy, blend shapes, and for skinned meshes the skinning source
// and the per-frame skinned copy.
void EditorExportBudget::_list_scene_meshes(const String &p_source_path) {
	Ref<PackedScene> scene = ResourceLoader::load(p_source_path);
	if (scene.is_null()) {
		return;
	}
	Ref<SceneState> state = scene->get_state();
	Set<Mesh *> seen;
	for (int n = 0; n < state->get_node_count(); n++) {
		for (int p = 0; p < state->get_node_property_count(n); p++) {
			Ref<Mesh> mesh = state->get_node_property_value(n, p);
			if (mesh.is_null() || seen.has(mesh.ptr())) {
				continue;
			}
			seen.insert(mesh.ptr());
			MeshInfo info;
			info.scene = p_source_path;
			info.name = mesh->get_name() != String() ? mesh->get_name() : String(state->get_node_name(n));
			Ref<ArrayMesh> array_mesh = mesh;
			info.blend_shapes = array_mesh.is_valid() ? array_mesh->get_blend_shape_count() : 0;
			for (int s = 0; s < mesh->get_surface_count(); s++) {
				int count = mesh->surface_get_array_len(s);
				info.vertices += count;
				bool skinned = mesh->surface_get_format(s) & Mesh::ARRAY_FORMAT_BONES;
				info.skinned = info.skinned || skinned;
				uint64_t raw = (uint64_t)count * 32;
				uint64_t decoded = (uint64_t)count * 36;
				info.estimate += raw + decoded + (uint64_t)info.blend_shapes * count * (32 + 24);
				if (skinned) {
					info.estimate += (uint64_t)count * (80 + 40 + 36);
				}
				int indices = mesh->surface_get_array_index_len(s);
				info.estimate += (uint64_t)MAX(indices, 0) * 2 * (skinned ? 2 : 1);
			}
			meshes.push_back(info);
		}
	}
}

void EditorExportBudget::_export_file(const String &p_path, const String &p_type, const Set<String> &p_features) {
	if (!enabled) {
		return;
	}
	if (p_type == "MeshLibrary" && strip_mesh_library_previews) {
		_strip_mesh_library(p_path);
		return;
	}
	if (!bake_fonts) {
		return;
	}
	if (p_type == "DynamicFont") {
		_bake_font(p_path);
		return;
	}
	// Fonts built into a scene or resource aren't baked; say so.
	String ext = p_path.get_extension().to_lower();
	if (ext == "tscn" || ext == "tres") {
		String text = FileAccess::get_file_as_string(p_path);
		if (text.find("[sub_resource type=\"DynamicFont\"") != -1) {
			font_skips.push_back(p_path + ": has a built-in DynamicFont, not baked (save it as its own file)");
		}
	}
}

void EditorExportBudget::_bake_font(const String &p_path) {
#ifdef MODULE_FREETYPE_ENABLED
	Ref<DynamicFont> font = ResourceLoader::load(p_path);
	if (font.is_null()) {
		font_skips.push_back(p_path + ": couldn't load, not baked");
		return;
	}
	String chars = font->get_export_characters();
	if (chars == String()) {
		chars = font_characters;
	}
	if (chars == String()) {
		chars = DynamicFont::get_default_export_characters();
	}
	FontBake bake;
	bake.path = p_path;
	Ref<BitmapFont> bitmap = font->bake_bitmap_font(chars, &bake.notes);
	if (bitmap.is_null()) {
		font_skips.push_back(p_path + ": no font data, not baked");
		return;
	}
	String tmp = EditorSettings::get_singleton()->get_cache_dir().plus_file("export_budget_font.res");
	Error err = ResourceSaver::save(tmp, bitmap);
	if (err != OK) {
		font_skips.push_back(p_path + ": couldn't save the baked font, not baked");
		return;
	}
	Vector<uint8_t> data = FileAccess::get_file_as_array(tmp);
	DirAccess::remove_file_or_error(tmp);
	bake.bytes_from = FileAccess::get_file_as_array(p_path).size();
	bake.bytes_to = data.size();
	font_bakes.push_back(bake);
	// Remapped: everything that loads the font file gets the BitmapFont.
	add_file(p_path.get_basename() + ".baked_font.res", data, true);
#else
	font_skips.push_back(p_path + ": this editor has no FreeType, not baked");
#endif
}

// A copy of the library without item previews, saved binary and remapped.
void EditorExportBudget::_strip_mesh_library(const String &p_path) {
	Ref<MeshLibrary> library = ResourceLoader::load(p_path, "MeshLibrary");
	if (library.is_null()) {
		return;
	}
	Ref<MeshLibrary> stripped = library->duplicate(); // items are shared, not copied
	Vector<int> ids = stripped->get_item_list();
	int count = 0;
	for (int i = 0; i < ids.size(); i++) {
		if (stripped->get_item_preview(ids[i]).is_valid()) {
			stripped->set_item_preview(ids[i], Ref<Texture>());
			count++;
		}
	}
	if (count == 0) {
		return;
	}
	String tmp = EditorSettings::get_singleton()->get_cache_dir().plus_file("export_budget_library.res");
	if (ResourceSaver::save(tmp, stripped) != OK) {
		return;
	}
	Vector<uint8_t> data = FileAccess::get_file_as_array(tmp);
	DirAccess::remove_file_or_error(tmp);
	add_file(p_path.get_basename() + ".stripped_library.res", data, true);
	library_strips.push_back(vformat("%s: %d preview(s) removed, %s -> %s", p_path, count, _size_text(FileAccess::get_file_as_array(p_path).size()), _size_text(data.size())));
}

void EditorExportBudget::_export_finished(const Ref<EditorExportPreset> &p_preset, const String &p_path) {
	if (!enabled) {
		return;
	}
	Vector<String> lines;
	String feature_list;
	for (Set<String>::Element *E = features.front(); E; E = E->next()) {
		feature_list += (feature_list == String() ? "" : ", ") + E->get();
	}
	lines.push_back("Export budget for " + p_path.get_file() + " (features: " + feature_list + ")");

	if (max_texture_size > 0) {
		int64_t from = 0;
		int64_t to = 0;
		for (int i = 0; i < texture_cuts.size(); i++) {
			from += texture_cuts[i].bytes_from;
			to += texture_cuts[i].bytes_to;
		}
		lines.push_back(vformat("Textures: %d of %d cut to %d px, %s -> %s in the pack.", texture_cuts.size(), textures_seen, max_texture_size, _size_text(from), _size_text(to)));
		for (int i = 0; i < texture_cuts.size(); i++) {
			const TextureCut &c = texture_cuts[i];
			lines.push_back(vformat("  WARNING: %s: %s -> %s (%s)", c.path, vformat("%dx%d", c.from.x, c.from.y), vformat("%dx%d", c.to.x, c.to.y), c.how));
		}
		for (int i = 0; i < texture_skips.size(); i++) {
			lines.push_back("  NOTE: " + texture_skips[i]);
		}
	} else {
		lines.push_back(vformat("Textures: %d, not cut (max_texture_size is off).", textures_seen));
	}

	if (bake_fonts) {
		lines.push_back(vformat("Fonts: %d DynamicFont(s) baked to BitmapFont.", font_bakes.size()));
		for (int i = 0; i < font_bakes.size(); i++) {
			const FontBake &b = font_bakes[i];
			lines.push_back(vformat("  WARNING: %s baked: %s", b.path, String(", ").join(b.notes)));
		}
		for (int i = 0; i < font_skips.size(); i++) {
			lines.push_back("  NOTE: " + font_skips[i]);
		}
	}

	if (audio_force_mono || audio_max_rate > 0 || audio_compress) {
		int64_t from = 0;
		int64_t to = 0;
		for (int i = 0; i < sample_cuts.size(); i++) {
			from += sample_cuts[i].bytes_from;
			to += sample_cuts[i].bytes_to;
		}
		lines.push_back(vformat("Audio: %d of %d sample(s) cut, %s -> %s (kept in RAM as loaded).", sample_cuts.size(), samples_seen, _size_text(from), _size_text(to)));
		for (int i = 0; i < sample_cuts.size(); i++) {
			const SampleCut &s = sample_cuts[i];
			lines.push_back(vformat("  WARNING: %s: %s -> %s (%s)", s.path, _size_text(s.bytes_from), _size_text(s.bytes_to), s.how));
		}
		for (int i = 0; i < sample_skips.size(); i++) {
			lines.push_back("  NOTE: " + sample_skips[i]);
		}
	}

	if (strip_mesh_library_previews) {
		lines.push_back(vformat("MeshLibrary previews: %d librar(ies) stripped.", library_strips.size()));
		for (int i = 0; i < library_strips.size(); i++) {
			lines.push_back("  " + library_strips[i]);
		}
	}

	if (meshes.size()) {
		uint64_t total = 0;
		int vertices = 0;
		for (int i = 0; i < meshes.size(); i++) {
			total += meshes[i].estimate;
			vertices += meshes[i].vertices;
		}
		lines.push_back(vformat("Meshes in imported scenes: %d, %d vertices, roughly %s of CPU memory without GPU skinning.", meshes.size(), vertices, _size_text(total)));
		for (int i = 0; i < meshes.size(); i++) {
			const MeshInfo &m = meshes[i];
			bool over = warn_mesh_vertices > 0 && m.vertices > warn_mesh_vertices;
			if (!over && m.vertices < 1000) {
				continue;
			}
			String what = m.scene + " " + m.name + vformat(": %d vertices%s%s, ~%s", m.vertices, m.skinned ? ", skinned" : "", m.blend_shapes ? vformat(", %d blend shapes", m.blend_shapes) : String(), _size_text(m.estimate));
			lines.push_back(String(over ? "  WARNING: " : "  ") + what + (over ? vformat(" (over %d)", warn_mesh_vertices) : String()));
		}
	}

	if (p_preset.is_valid() && p_preset->get_script_export_mode() == EditorExportPreset::MODE_SCRIPT_TEXT) {
		lines.push_back("Scripts: exported as text and parsed at load; the preset's \"Compiled\" script mode skips that.");
	}

	String report;
	for (int i = 0; i < lines.size(); i++) {
		print_line(lines[i]);
		report += lines[i] + "\n";
	}
	String report_path = p_path.get_base_dir().plus_file(p_path.get_file().get_basename() + ".budget.txt");
	FileAccess *f = FileAccess::open(report_path, FileAccess::WRITE);
	if (f) {
		f->store_string(report);
		f->close();
		memdelete(f);
		print_line("Export budget written to " + report_path);
	}
}
