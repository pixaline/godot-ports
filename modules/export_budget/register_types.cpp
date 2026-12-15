/*************************************************************************/
/*  register_types.cpp                                                   */
/*************************************************************************/

#include "register_types.h"

#include "editor/editor_export.h"
#include "editor/editor_node.h"
#include "export_budget.h"

static void _add_export_budget_plugin() {
	Ref<EditorExportBudget> plugin;
	plugin.instance();
	EditorExport::get_singleton()->add_export_plugin(plugin);
}

void register_export_budget_types() {
	EditorExportBudget::register_settings();
	EditorNode::add_init_callback(_add_export_budget_plugin);
}

void unregister_export_budget_types() {
}
