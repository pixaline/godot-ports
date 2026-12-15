/*************************************************************************/
/*  register_types.cpp                                                   */
/*************************************************************************/

#include "register_types.h"

#include "editor/editor_export.h"
#include "editor/editor_node.h"
#include "export_budget.h"

// First among the export plugins: the first one to remap a file wins, and the
// editor's text-to-binary converter (added earlier) would otherwise take every
// .tres/.tscn, so fonts and libraries saved as text would never reach us.
static void _add_export_budget_plugin() {
	EditorExport *exp = EditorExport::get_singleton();
	Vector<Ref<EditorExportPlugin>> others = exp->get_export_plugins();
	for (int i = 0; i < others.size(); i++) {
		exp->remove_export_plugin(others[i]);
	}
	Ref<EditorExportBudget> plugin;
	plugin.instance();
	exp->add_export_plugin(plugin);
	for (int i = 0; i < others.size(); i++) {
		exp->add_export_plugin(others[i]);
	}
}

void register_export_budget_types() {
	EditorExportBudget::register_settings();
	EditorNode::add_init_callback(_add_export_budget_plugin);
}

void unregister_export_budget_types() {
}
