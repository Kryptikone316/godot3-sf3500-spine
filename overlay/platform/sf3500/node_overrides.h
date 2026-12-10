/* nodes.ini next to the program (optional): change properties of the game's nodes as they enter the scene tree, for
 * things that do not come through on this device (a shape too fine for its low resolution, say). The game file is not
 * changed. One per line:   end/of/node/path : property = value (written as in a .tscn)
 * or, for a node inside every instance of a scene:      res://path/of/scene.tscn::child/path : property = value
 * or, to hold a file in memory that the game would load again and again:   res://path/of/file : keep = true
 * or, to add a node with a script of the port's own to every instance of a scene:   res://scene.tscn : add_script = "file.gd"
 * or, to keep only the newest N instances of a scene:   res://path/of/scene.tscn : max_alive = N
 * light.ini (same format) is read as well when the player picks "Effects: Light" on the settings screen. */
#ifndef SF3500_NODE_OVERRIDES_H
#define SF3500_NODE_OVERRIDES_H

class SceneTree;

void pt_node_overrides_start(SceneTree *p_tree); // before the tree is initialised, so the first scene is covered too
void pt_node_overrides_finish();

#endif
