#include "node_overrides.h"

#include "core/class_db.h"
#include "core/io/resource_loader.h"
#include "core/script_language.h"
#include "scene/2d/node_2d.h"
#include "core/list.h"
#include "core/variant_parser.h"
#include "scene/main/node.h"
#include "scene/main/scene_tree.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

class PTNodeOverrides : public Object {
	GDCLASS(PTNodeOverrides, Object);

	struct Override {
		String name; // the node's own name: cheap first test
		String path; // the end of its path
		StringName property;
		Variant value;
	};
	Vector<Override> list;

	struct Limit {
		String scene; // res://... of the scene whose instances are limited
		int max;
		List<ObjectID> alive; // oldest first
	};
	Vector<Limit *> limits;

	struct ChildOverride {
		String scene; // res://... of the instanced scene
		NodePath child; // a node inside each instance
		StringName property;
		Variant value;
	};
	Vector<ChildOverride> children;

	Vector<RES> kept; // resources held in memory for the whole run

	struct Helper {
		String scene; // res://... of the instanced scene
		Ref<Script> script; // added to each instance as a child node
	};
	Vector<Helper> helpers;

	void _limit(Limit *p_limit, Node *p_node) {
		for (List<ObjectID>::Element *E = p_limit->alive.front(); E;) {
			List<ObjectID>::Element *next = E->next();
			if (!ObjectDB::get_instance(E->get())) p_limit->alive.erase(E);
			E = next;
		}
		p_limit->alive.push_back(p_node->get_instance_id());
		while (p_limit->alive.size() > p_limit->max) {
			Node *oldest = Object::cast_to<Node>(ObjectDB::get_instance(p_limit->alive.front()->get()));
			if (oldest) oldest->queue_delete();
			p_limit->alive.pop_front();
		}
	}

	void _node_added(Node *p_node) {
		if (limits.size() || children.size() || helpers.size()) {
			String scene = p_node->get_filename();
			for (int i = 0; i < helpers.size() && !scene.empty(); i++) {
				if (helpers[i].scene != scene) continue;
				Node2D *helper = memnew(Node2D);
				helper->set_script(helpers[i].script.get_ref_ptr());
				p_node->call_deferred("add_child", helper); // the node is still setting up its children
			}
			for (int i = 0; i < children.size() && !scene.empty(); i++) {
				if (children[i].scene != scene) continue;
				Node *child = p_node->get_node_or_null(children[i].child);
				if (child) child->set(children[i].property, children[i].value);
			}
			for (int i = 0; i < limits.size() && !scene.empty(); i++)
				if (limits[i]->scene == scene) _limit(limits[i], p_node);
		}
		String name = p_node->get_name();
		String path;
		for (int i = 0; i < list.size(); i++) {
			if (list[i].name != name) continue;
			if (path.empty()) path = p_node->get_path();
			if (path.ends_with("/" + list[i].path)) p_node->set(list[i].property, list[i].value);
		}
	}

protected:
	static void _bind_methods() {
		ClassDB::bind_method(D_METHOD("_node_added", "node"), &PTNodeOverrides::_node_added);
	}

public:
	int load(const char *p_file) {
		FILE *f = fopen(p_file, "r");
		if (!f) return 0;
		int count = 0;
		char line[1024];
		while (fgets(line, sizeof(line), f)) {
			String l;
			l.parse_utf8(line);
			l = l.strip_edges();
			if (l.empty() || l.begins_with("#")) continue;
			int colon = l.find(" : "); // spaced, so that res:// paths can stand on the left
			if (colon >= 0) colon++;
			int equals = colon < 0 ? -1 : l.find("=", colon);
			if (colon <= 0 || equals < 0) continue;
			Override o;
			o.path = l.substr(0, colon).strip_edges();
			o.name = o.path.get_file();
			o.property = l.substr(colon + 1, equals - colon - 1).strip_edges();
			VariantParser::StreamString stream;
			stream.s = l.substr(equals + 1, l.length() - equals - 1).strip_edges();
			String error;
			int error_line = 0;
			if (VariantParser::parse(&stream, o.value, error, error_line) != OK) {
				fprintf(stderr, "pt: %s: line ignored: %s\n", p_file, l.utf8().get_data());
				continue;
			}
			count++;
			if (o.path.begins_with("res://") && String(o.property) == "keep") {
				if (ResourceLoader::exists(o.path)) kept.push_back(ResourceLoader::load(o.path));
			} else if (o.path.begins_with("res://") && String(o.property) == "add_script") {
				char cwd[1024];
				String file = o.value;
				if (!file.is_abs_path() && getcwd(cwd, sizeof(cwd))) file = String(cwd).plus_file(file);
				Helper helper;
				helper.scene = o.path;
				helper.script = ResourceLoader::load(file);
				if (helper.script.is_valid()) helpers.push_back(helper);
				else fprintf(stderr, "pt: %s: script not loaded: %s\n", p_file, file.utf8().get_data());
			} else if (o.path.begins_with("res://") && String(o.property) == "max_alive") {
				Limit *limit = memnew(Limit);
				limit->scene = o.path;
				limit->max = MAX(1, (int)o.value);
				limits.push_back(limit);
			} else if (o.path.begins_with("res://") && o.path.find("::") < 0) {
				// a property of a resource (a font's size, a style box's margin): "res://gui/font.tres : size = 40". The resource
				// is loaded now and kept, so every scene that asks for it gets this one.
				RES r = ResourceLoader::exists(o.path) ? ResourceLoader::load(o.path) : RES();
				if (r.is_valid()) {
					r->set(o.property, o.value);
					kept.push_back(r);
				} else {
					fprintf(stderr, "pt: %s: resource not found: %s\n", p_file, o.path.utf8().get_data());
				}
			} else if (o.path.begins_with("res://") && o.path.find("::") > 0) {
				ChildOverride c;
				c.scene = o.path.substr(0, o.path.find("::"));
				c.child = NodePath(o.path.substr(o.path.find("::") + 2, o.path.length()));
				c.property = o.property;
				c.value = o.value;
				children.push_back(c);
			} else {
				list.push_back(o);
			}
		}
		fclose(f);
		fprintf(stderr, "pt: %s: %d changes\n", p_file, count);
		return count;
	}

	~PTNodeOverrides() {
		for (int i = 0; i < limits.size(); i++) memdelete(limits[i]);
	}
};

static PTNodeOverrides *s_overrides = NULL;

void pt_node_overrides_start(SceneTree *p_tree) {
	if (!p_tree) return;
	ClassDB::register_class<PTNodeOverrides>();
	s_overrides = memnew(PTNodeOverrides);
	int count = s_overrides->load("nodes.ini");
	if (getenv("PT_MEDIUM")) count += s_overrides->load("medium.ini"); // "Effects: Medium" on the settings screen
	if (getenv("PT_LIGHT")) count += s_overrides->load("light.ini"); // "Effects: Light" on the settings screen
	if (count) {
		p_tree->connect("node_added", s_overrides, "_node_added");
	}
}

void pt_node_overrides_finish() {
	if (s_overrides) {
		memdelete(s_overrides);
		s_overrides = NULL;
	}
}
