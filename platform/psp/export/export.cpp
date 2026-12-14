/**************************************************************************/
/*  export.cpp                                                            */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/


#include "export.h"

#include "editor/editor_export.h"
#include "platform/psp/logo.gen.h"
#include "scene/resources/texture.h"

// Exports like the desktop platforms: the template EBOOT is copied to the
// chosen path (name it EBOOT.PBP) and the project goes into EBOOT.pck next
// to it. Copy both into ms0:/PSP/GAME/<YourGame>/.
class EditorExportPlatformPSP : public EditorExportPlatformPC {
public:
	virtual void get_preset_features(const Ref<EditorExportPreset> &p_preset, List<String> *r_features) {
		if (p_preset->get("texture_format/s3tc")) {
			r_features->push_back("s3tc"); // The GE samples DXT1/3/5 directly.
		}
		r_features->push_back("32");
	}

	virtual void get_platform_features(List<String> *r_features) {
		r_features->push_back("psp");
		r_features->push_back("mobile");
		r_features->push_back("s3tc");
		r_features->push_back(get_os_name());
	}
};

void register_psp_exporter() {
	Ref<EditorExportPlatformPSP> platform;
	platform.instance();

	Ref<Image> img = memnew(Image(_psp_logo));
	Ref<ImageTexture> logo;
	logo.instance();
	logo->create_from_image(img);
	platform->set_logo(logo);
	platform->set_name("PSP");
	platform->set_extension("pbp");
	platform->set_release_32("psp_release.pbp");
	platform->set_debug_32("psp_debug.pbp");
	platform->set_release_64("psp_release.pbp");
	platform->set_debug_64("psp_debug.pbp");
	platform->set_os_name("PSP");
	platform->set_chmod_flags(0644);

	EditorExport::get_singleton()->add_export_platform(platform);
}
