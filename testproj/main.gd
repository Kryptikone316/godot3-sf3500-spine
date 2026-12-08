extends Node2D
# Same Line2D bars as the game's stat panels: width 1, fractional y, growing by 0.5 px per frame towards a target.
var lines = []
var targets = []
func mk(pos, pts, col):
	var l = Line2D.new()
	l.position = pos
	l.points = PoolVector2Array(pts)
	l.width = 1.0
	l.default_color = col
	add_child(l)
	lines.append(l)
func _ready():
	# static, like characterselect (level 28 px wide at y 121.5, hp 61 px wide at y 141.497)
	mk(Vector2(38, 121.5), [Vector2(0,0), Vector2(28,0)], Color(0.917647, 1, 0.866667, 1))
	mk(Vector2(5, 141.497), [Vector2(0,0), Vector2(61,0)], Color(0.988235, 0.933333, 0.898039, 1))
	# animated, like the battle box: start at zero length, creep towards a target by 0.5 px per frame
	mk(Vector2(40, 40.0 - 5.547), [Vector2(0,0), Vector2(0,0)], Color(0.988235, 0.933333, 0.898039, 1))
	mk(Vector2(10, 60.0 + 14.5), [Vector2(0,0), Vector2(0,0)], Color(0.988235, 0.933333, 0.898039, 1))
	mk(Vector2(10, 80.497), [Vector2(0,0), Vector2(61,0)], Color(0.988235, 0.933333, 0.898039, 1))
	targets = [0, 0, 17.3, 44.0, 30.2]
func _process(delta):
	for i in [2, 3, 4]:
		var l = lines[i]
		var x = l.get_point_position(1).x
		if x > targets[i]:
			l.set_point_position(1, Vector2(x - 0.5, 0))
		x = l.get_point_position(1).x
		if x < targets[i]:
			l.set_point_position(1, Vector2(x + 0.5, 0))
