extends CharacterBody3D

@export var speed := 4.0
var hits := 0

func _physics_process(delta: float) -> void:
	var dir := Input.get_action_strength("move_right")
	velocity.x = dir * speed
	velocity.z = randf_range(-0.0, 0.0)
	move_and_slide()
