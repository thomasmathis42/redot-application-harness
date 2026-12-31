# Differential editor-operation fixture

Hand-written Redot 26.3 project using the 4.4-compatible text scene format and
`gl_compatibility`. Import and edit only temporary copies. See
[`tests/differential/README.md`](../../differential/README.md) for the case schema,
stock-reader invocation, and comparison contract.

The project includes native and custom node types, inherited/instanced scenes, editable
children and overrides, unique names, bound and unbound signals, internal/external
resources, NodePath containers, animations, transformed nodes, Container layout, and
an editor tool script. `cyclic/a.tscn` depends on `cyclic/b.tscn` without an initial
cycle; the tested instance operations would introduce one. `inherited.tscn` is also
the fixture for refused root deletion.

`scripts/nodepaths.gd` uses the verified 26.3 internal no-NodePath hint value because
that enum is not exposed to GDScript. `warnings.tscn` intentionally has configuration
warnings for operation 5; these are not script/import errors. The `Hero` custom type
has no collision shape until a caller supplies one, like a newly created native body.

`branches.tscn` (a branch with a unique-name child, a nested instance and a Control branch),
`overwrite_me.tscn` and `thingy.tscn` (a custom-type node) serve the M6c scene-operation cases. They
are scenes only: a new script or imported asset would add a sidecar to every existing golden.
The review round added `hidden_ancestor.tscn` (a scene-owned scripted node below a foreign node of a
non-editable instance), `editable_branch.tscn` (a branch holding an instance with editable children),
`thingy_other.tscn` (a custom-type node carrying a different script) and `overwrite_uid.tscn` (a scene
with a fixed UID, an overwrite target).

`keys.tscn` and `keys_reset.tscn` serve the M6c animation-key cases (`keys-*`): a Node2D with a Sprite2D, a Label, a
Group/Sub and an AnimationPlayer whose built-in library holds `walk` (value tracks for position and modulate and a
Bezier track for rotation) and `idle` in the first scene, and a RESET animation next to `walk` in the second.
The cases that need an animation in an external library or a built-in one next to it use `animated.tscn`.
`keys_near.tscn` is `keys.tscn` with the middle position key of `walk` at 0.500001 instead of 0.5 plus a
`shadow` animation with position keys at 0, 0.5, 0.500015 and 1.5, for the approximate-overlap refusals (known
issue E33, including multi-key moves where a selected key shadows an unselected one). They are scenes only,
for the same reason.
