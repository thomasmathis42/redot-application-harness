# RAH operating manual

**Handoff is experimental. Keep version control or a backup of your project.**
Recovery covers process interruption with intact storage, not power loss or an OS crash:
GDScript has no durable-flush API. Another writer can still save in the instant between
the bridge's last file check and replacement; the window is kept as small as possible.
Custom import plugins that write extra files while an asset is reimported aren't
detected, and those files aren't in the restore point.

This is the longer manual for agents using the Redot Application Harness (RAH). The short
version is [SKILL.md](SKILL.md). See section 17 of the repository design for milestones.

This manual describes the implemented surface on Windows with Redot 26.3 stable, API 1, and bridge 0.4.0, including read and write
tools, node and scene operations, resource and import tools, file operations, animation
keys, sprite art and sprite sheets, TileSet atlas tiles and tile brushes, bridge handoff, live
mode, playtesting, GPU mode and screenshots, release-parity export/runs,
the add-on/manifest API and verified adapters for add-on buttons.

The `guide` tool serves this manual from the build. With no `section` (or empty), it
returns this preamble and the table of contents (`sections`). Pass `section` with the
title of one `## ` heading below to read that section, or `section: "all"` for the full
manual.

## Starting from scratch

Call `project_create {"project":"demo"}` to open a private sandbox. Use 1-48
lowercase letters, digits, dashes or underscores starting with a letter. The alias
is scoped to the startup project and session. Repeating it resumes saved work.
Refresh tools after switching. No source directory or bridge is created.

- `scene_create {path, name, type?}` saves a new .tscn with a Node, Node2D
  (default), Node3D or Control root. Use settings_set for application/run/main_scene.
- `script_write {path, source, expected_sha256?}` checks GDScript (1 MiB maximum)
  before saving. Write dependencies first. To replace a script, pass its current
  disk hash from script_validate. Only use trusted source, which can run as you.
- `shader_write {path, source, expected_sha256?}` validates a standalone
  `.gdshader` with the Redot shader language compiler before writing. Use
  at most 1 MiB and omit `#` directives and includes. Keep the returned
  `sha256` for replacement or get it from `project_snapshot.files`.
  Use `resource_create` with class `ShaderMaterial`
  and `properties: {"shader":{"resource":"res://effect.gdshader"}}`, then
  assign the saved material to a node. Check the result in GPU mode.
- `asset_import {path, base64}` accepts canonical base64 for a new PNG, JPEG,
  WebP, nonempty WAV with a finalized RIFF length, Ogg Vorbis, MP3,
  TTF, OTF, WOFF, WOFF2 or GLB file (4 MiB
  maximum decoded). GLB requires standard glTF 2 with one embedded binary buffer,
  optional PNG or JPEG images stored in buffer views, native PBR materials,
  no URIs and no declared extensions. Up to 32 images may be embedded,
  with at most 4096 pixels per side and 16,777,216 pixels combined.
  The importer keeps textures inside the model. Supply trusted bytes, never a host
  path. The editor must import and load the asset. Revert file writes
  with `transaction_revert` using the returned transaction id.
- `asset_import_chunk {path, base64, offset, total_bytes, sha256}` uploads a
  file of 1 byte to 64 MiB in pieces. Send independent canonical base64 chunks of
  at most 4 MiB decoded, in order, with `offset` counting decoded bytes.
  `sha256` is the lowercase digest of the whole file and stays the same on
  every chunk. Successful replies have `complete` and `next_offset`. On a
  sequence conflict use `details.next_offset`, or restart at offset 0. Intermediate chunks
  write nothing. The final chunk checks the digest and imports exactly like
  `asset_import`, returning the file digest and a transaction id. One upload
  is staged per editor. An editor restart or `project_switch` discards it.
  Formats, create-only and no host paths match `asset_import`.
- These file creation tools require a res:// file in an existing folder.
- `node_set_group {scene, node, group, enabled, save?}` adds or removes
  persistent membership. Group names starting with an underscore are reserved.
- `node_set_connection {scene, from, signal, to, method, enabled, deferred?, one_shot?, save?}`
  connects a declared signal to an existing instance method when enabled.
  Disable it to disconnect. Only pass flags when connecting. Change flags
  by disconnecting first. The editor checks argument count and declared
  variant types. Test dynamic values and object classes in a game run.
  For example, after attaching the receiver script,
  use `{"scene":"res://main.tscn","from":"Start","signal":"pressed","to":".","method":"_on_start","enabled":true}`.
  Bound, inherited and runtime connections are protected.
- Both node tools use local nodes in a non-inherited scene. Use `.` for
  the root. Each change is one scene undo action and saves by default.
  Repeating an identical request returns `changed: false` without saving.
  With `save: false`, call `scene_save` before checking `scene_read` groups
  and connections.
- `node_look_at_3d {scene, node, target, up?, save?}` aims a local
  `Node3D` along its negative Z axis. Use `.` for the root. Supply a
  world-space point as `target: [x,y,z]`. The optional `up` direction
  controls roll and defaults to `[0,1,0]`. When aiming straight down,
  try `[0,0,-1]` for up. See [Lighting a 3D scene](#lighting-a-3d-scene).
  - The target must differ from the node position. Avoid zero up vectors
    and up directions parallel to the line of sight. Use positive uniform
    scale on the node and its parent chain. Reflections, skew, inherited
    scenes and instance internals are unsupported.
  - The edit preserves position and scale and takes one scene undo step.
    It saves by default. Use `save: false` to keep the edit in memory.
    An already aimed node returns `changed: false` without saving pending
    edits. This is a one-time rotation. Use a script to track a moving target.
- `mesh_create_collision {scene, node, kind, save?}` generates static collision
  for a local `MeshInstance3D` in a non-inherited scene. Use `.` for a mesh
  root. For example, to make a walkable floor, call
  `{"scene":"res://level.tscn","node":"Floor","kind":"trimesh"}`.
  - `trimesh` follows triangle faces, including gaps and recesses.
  - `convex` makes a single hull and fills in recesses.
  - `multiple_convex` decomposes the mesh into one or more convex hulls.
    It accepts up to 250,000 input triangles and returns at most 32 hulls.
    Use closed geometry with volume for both convex modes.
  - The tool adds a `StaticBody3D` named `<mesh name>_col` under the mesh.
    The body inherits the mesh transform. Use uniform scale for reliable
    physics. The scene root owns the body and
    every `CollisionShape3D`. The reply includes scene-relative paths in
    `body` and `shapes`, plus `shape_count`. A child with that name causes a
    `conflict`. Inspect it before deciding whether to replace it.
  - The change is one undo action and saves by default. With `save: false`,
    use `scene_save` before running the game. After saving, check the paths
    with `scene_read` and test contact with `game_run`. Generated shapes do
    not update automatically when the source mesh changes. Instanced scene
    internals are protected. Edit their original scene when possible.
- `node_set_properties {scene, node, properties, save?}` takes an object of
  1-64 inspector fields using node_set_property encoding. All are checked first.
  One editor undo reverses the batch. Read values back from the returned values.
- `export_preset_create {exclude_filter?}` adds the first unsigned Windows Desktop x86_64
  preset with a separate PCK. Pass up to 128 project-relative globs in an array
  such as `["tests/*", "tools/*"]` to exclude development resources from the
  export. Source snapshots still include those files. Existing configuration is protected. Reopen the
  project after reverting a loaded preset. The portable launcher can provision
  verified templates on startup with --template-config and --template-python.

## Building in batches

Each sandbox call below commits one transaction if files changed. On failure RAH
restores the files for that call. Earlier successful calls remain committed.
Use transaction_revert with the returned transaction id to undo a saved batch.
Restart after reverting project settings. Use separate calls for existing files.

- `resource_create_many` takes 1-64 resources. Each entry has path, class and
  optional properties as in resource_create. Use new .tres or .res destinations
  in existing folders. List dependencies before resources that reference them.
- `scene_build` creates a new .tscn from 1-256 named nodes, root first.
  Omit parent on the root. Children default to parent ".". For deeper nesting,
  give the root-relative path of an earlier parent, such as "HUD/Score".
  Give a type and optional compatible non-tool script, or use instance for a
  saved child scene. Supply up to 64 node_set_properties fields per node.
  Scripts attach before properties so exported values can be set. To embed
  a new resource, pass a value such as
  `{"new":"LabelSettings","properties":{"font_size":29}}` for a Label's
  `label_settings`. The new scene stays closed. Failure messages use
  zero-based entry indices.
- `settings_set_many` takes 1-128 keys with settings_set values. A null value
  erases a key. Set create to true to permit new keys. All values are checked
  before the single save.

For example, send these arguments in order to resource_create_many, scene_build
and settings_set_many in a new project.

```json
{"resources":[{"path":"res://title.tres","class":"LabelSettings","properties":{"font_size":32}}]}
{"path":"res://main.tscn","nodes":[{"name":"Main","type":"Node2D"},{"name":"Title","type":"Label","properties":{"text":"Ready","label_settings":{"resource":"res://title.tres"}}}]}
{"settings":{"application/run/main_scene":"res://main.tscn","application/config/name":"Demo"},"create":true}
```

## Lighting a 3D scene

Create an orange box against a blue background in an empty project. Send
the four lines below to `resource_create_many`, `scene_build`, then
`node_look_at_3d` twice, in order.

```json
{"resources":[{"path":"res://box.tres","class":"BoxMesh"},{"path":"res://paint.tres","class":"StandardMaterial3D","properties":{"albedo_color":{"type":"Color","text":"Color(0.92, 0.3, 0.08, 1)"},"roughness":0.7}},{"path":"res://studio.tres","class":"Environment","properties":{"background_mode":1,"background_color":{"type":"Color","text":"Color(0.1, 0.18, 0.35, 1)"}}}]}
{"path":"res://studio.tscn","nodes":[{"name":"Studio","type":"Node3D"},{"name":"Box","type":"MeshInstance3D","properties":{"mesh":{"resource":"res://box.tres"},"material_override":{"resource":"res://paint.tres"}}},{"name":"World","type":"WorldEnvironment","properties":{"environment":{"resource":"res://studio.tres"}}},{"name":"Key","type":"DirectionalLight3D","properties":{"position":{"type":"Vector3","text":"Vector3(-2, 4, 3)"},"light_energy":1.5}},{"name":"View","type":"Camera3D","properties":{"position":{"type":"Vector3","text":"Vector3(2, 1, 3)"},"fov":45,"current":true}}]}
{"scene":"res://studio.tscn","node":"Key","target":[0,0,0]}
{"scene":"res://studio.tscn","node":"View","target":[0,0,0]}
```

The camera sees the origin from an angle. Moving a directional light alone
does not change its rays. Here its position and the target determine the
rotation. For a point source use `OmniLight3D`. To aim a cone, use
`SpotLight3D` with the same target.

In GPU mode run `game_run` with
`{"scene":"res://studio.tscn","duration":0.5,"screenshots":{"at":[0.3]}}`.
Inspect the centre and background. To adjust the shot, use
`node_set_property` for the camera's `fov` or the light's `light_energy`.
Use `resource_set_property` for `albedo_color` on `paint.tres` or
`background_color` on `studio.tres`. Editing a shared material affects
every mesh using it. Assign a separate `material_override` for one mesh.

## Inspecting a 3D view

Use `game_run` in data or GPU mode to inspect the running scene through
its active camera. For the studio above, with a 640 by 360 viewport, try

```json
{"scene":"res://studio.tscn","duration":0.5,"view_3d":{"at":[0.3],"nodes":["Box"],"points":[[320,180]]}}
```

Choose 1 to 8 times in seconds from zero through the duration. They must
land on different physics frames. Request up to 16 distinct scene-relative
mesh paths (512 characters each, `.` for the root) and up to 16 viewport
points in logical pixels from the top left (coordinates within +/-1 billion).
Supply at least one mesh or point, or set `clearance` to true. Use a single noninteractive run.
Groups, interactive play and `game_run_template` do not support this option.

`views_3d` lists only requested frames reached, in time order. Each row
gives `frame`, `t`, viewport `size` and a status. An `ok` row names the
`camera` and lists `objects` and `picks` in request order. Check
`camera_clip_risks` for requested meshes that may be cutting into the view.

- Set `clearance` to true to find walls or cover even when you don't know
  their paths. For example, use `"view_3d":{"at":[0,0.25],"clearance":true}`.
  At each sample RAH tests the near plane against undeformed MeshInstance3D
  triangles in the main view. This excludes CSG, GridMap and MultiMesh
  geometry. The row's `clearance` has `status` of `clear` or
  `intersecting`, a `count` of intersecting meshes, up to 16 paths in `nodes` and
  `truncated`. Only triangle cuts within the view count. A camera wholly
  inside a large mesh can still report clear. Check the box warning below
  and GPU frames too. Missing clearance means the scan was unavailable.
- With `clearance` enabled, each requested `in_view` mesh also reports
  `bounds_fraction`, the fraction of the viewport covered by its clipped
  bounding rectangle. This includes gaps and hidden parts. Check `framing`
  before trusting a clear occlusion result. A near-plane cut gives
  `near_cut`, followed in priority by the box heuristic `inside_bounds`.
  Otherwise the sampled rays give `visible`, `partial`, `blocked` or
  `unknown`. Compare frames before and after turning near obstacles,
  including corners. Confirm the subject remains visible after input stops.
- An `in_view` object has geometric `bounds` as [left, top, width, height].
  `clipped` means the camera frustum cut away some geometry. Other statuses
  are `behind`, `outside`, `hidden`, `layer_masked`, `other_viewport`,
  `missing`, `not_mesh`, `empty` and `invalid`.
- For an `in_view` mesh, `near_clipped` means the near plane cuts a
  triangle within the view. `camera_inside_bounds` tests the camera
  origin against the box around the undeformed vertices in mesh space.
  `camera_clip_risk` flags a near cut, or a camera inside that box with
  projected bounds spanning at least 90% of both viewport dimensions.
  The row lists flagged paths in request order. A box can enclose empty
  space. Confirm warnings with GPU frames and repeat at a clear angle.
  For an orbit camera, back the character against high cover and turn
  both ways. A mesh can fill the screen even when occlusion is clear.
- `occlusion` estimates obstruction on a 3 by 3 grid over the bounds.
  `samples` counts rays hitting the target. `blocked` counts those that
  hit another mesh first and `blockers` names those nearest meshes.
  The estimate is `clear`, `partial`, `blocked` or `unknown` (no target hits).
- Each pick echoes its `point`. A `hit` gives the nearest mesh's `node` and
  world `position`, even without a collider. Other results are `miss` and
  `outside`. The right and bottom edges are outside.

A sample can report `no_scene`, `no_camera`, `invalid_camera` or `limit`.
ImmediateMesh, dynamic-update triangle surfaces or unusable triangle
data can give `unsupported_geometry` for the whole sample. The scan
allows 10,000 scene nodes, 512 eligible meshes, 500,000 triangles and
512 characters per candidate path. Check for `encoder_truncated` too.

The test uses undeformed, double-sided MeshInstance3D triangles in the
current scene and main viewport, including unrequested blockers. It skips
SubViewport contents and geometry outside the scene. Materials,
transparency, skinning, shader displacement, visibility ranges and other
renderers can change what appears on screen. Confirm the image with GPU
`screenshots` at matching times. Samples normally follow physics. On a frame
with a screenshot they wait for the draw, including idle updates. Time
zero samples startup, while screenshots start at frame one. Check `size`
before choosing points. Without viewport stretch the headless display
can use 64 by 64 even when the GPU window is larger.

## Inspecting 3D physics

Use `physics_3d` in a single noninteractive `game_run` to check which
physics objects interact. For the studio scene above, send the first
request to `mesh_create_collision` and the second to `game_run`.

```json
{"scene":"res://studio.tscn","node":"Box","kind":"trimesh"}
{"scene":"res://studio.tscn","duration":0.5,"physics_3d":{"at":[0.3],"nodes":["Box/Box_col"],"rays":[{"from":[0,2,0],"to":[0,-2,0]},{"from":[0,2,0],"to":[0,-2,0],"exclude":["Box/Box_col"]}]}}
```

The first ray should hit the box's top at y = 0.5. The second should
miss. Use `view_3d` in the same run to compare a visible mesh with its
collision geometry. Physics samples always use the physics callback,
even on a screenshot frame that later includes idle updates.

- `at` accepts 1 to 8 times in seconds on distinct physics frames through
  the duration. Frame zero runs before the first physics callback of
  the scene. Later samples follow the scene's physics processing. Contacts
  and overlaps reflect the most recent physics server update, so moving a
  node can take a tick to change them.
- Supply up to 16 distinct `nodes` and 16 `rays`, at least one in total.
  Paths are scene-relative, up to 512 characters, with `.` for the root.
  Groups, interactive sessions and `game_run_template` are unsupported.
- Each ray needs distinct `from` and `to` world points with three finite
  coordinates each, within +/-1 billion. The default checks bodies on all
  32 layers and skips areas. Set `bodies` or `areas` to change that filter,
  keeping at least one enabled. `collision_mask` is an unsigned 32-bit
  integer. Mask 5 selects layers 1 and 3. Zero selects none. Use `exclude`
  for up to 16 distinct collision object paths in the main physics world.

The result's `physics_3d` array contains only sampled frames, in time order,
with `frame`, `t`, `status` and, for `ok` rows, `objects` and `rays` in request
order. A missing scene gives `no_scene`. Check for `encoder_truncated`.

- Each collision object reports its type, world position, `collision_layer`
  and `collision_mask`. Other paths report `missing` or `not_collision_object`.
- A rigid body needs positive `max_contacts_reported` to report contacts.
  RAH leaves that limit and `contact_monitor` unchanged. Check
  `contact_status` for `disabled` or `unavailable` before interpreting
  `contact_count`. When `contact_count_at_engine_cap` is true the engine
  may have omitted contacts. A `sleeping` body can retain earlier contacts.
  A character body reports its last `move_and_slide` collisions even when
  that call was on an earlier frame. Both list up to 16 `contacts` with collider
  paths, world positions and normals, and flag longer lists with `truncated`.
- An area reports `monitoring`, `monitorable` and `overlap_status`. With
  monitoring off it reports `disabled`. Otherwise `overlapping_bodies` and
  `overlapping_areas` list up to 16 sorted paths each, with corresponding
  `_count` and `_truncated` fields.
- Rays query the main viewport's physics world. A `hit` gives the nearest
  collider path, shape index, world position and normal, and layer and
  mask when known. A server-only hit may lack a node path. Rays starting
  inside a shape use Redot's default of ignoring that inside hit. Check
  for `miss`, `invalid_exclude` or `unavailable` before using hit fields.

## Inspecting 3D motion

Use `game_run.motion_3d` to follow an actor, inspect its navigation goal
and check which animation is playing. Try this on the studio scene above.
The stationary box should report `stuck: true` on the second sample.

```json
{"scene":"res://studio.tscn","duration":0.5,"motion_3d":{"at":[0,0.5],"nodes":["Box"],"stuck_distance":0.01}}
```

For a moving character, request the body, its NavigationAgent3D and its
AnimationPlayer by their separate scene-relative paths. Supply 1 to 16
distinct `nodes` and 1 to 8 times in seconds on distinct physics frames.
The same timing and path rules apply as for [physics](#inspecting-3d-physics).
You can combine both with `view_3d` on a single noninteractive sandbox run.

Read `motion_3d` rows in time order. Each has `frame`, `t`, `status` and,
when the scene exists, `objects` in request order. Check for `no_scene`,
`missing`, `unsupported`, early termination and `encoder_truncated`.

- A Node3D reports world `position`. From the second continuous sample,
  `elapsed` is simulated seconds, `distance` sums each physics tick's travel,
  `displacement` is straight-line distance between endpoints and `speed` is
  average travel per second. Losing or replacing a node resets its interval.
  Set `stuck_distance` (0 to 1 billion world units) to add `stuck` when
  distance is at most that threshold. Choose intervals when movement is
  expected. Waiting also counts, and walking in circles can exceed the
  threshold despite making no net progress. Teleports also count as travel.
- To check which way a model travels, set `forward_axis` to `"-z"` or
  `"+z"` according to the model's local front. Sample the model node itself.
  `facing` is the normalized world direction at the sample when defined.
  For continuous intervals with net displacement above 0.00001 units,
  `facing_dot` measures alignment with that displacement, from −1 (opposite)
  to 1 (aligned). `moving_backward` is true below −0.5. Check straight
  walks separately from turns, strafing and deliberate backpedaling.
  Over a continuous interval, `backward_distance` sums steps longer than
  0.00001 world units with alignment below -0.5 against the facing at
  the end of each step. `backward_fraction` divides that by total travel,
  even on a round trip. Both are omitted for negligible travel or a
  significant step with no usable facing. Confirm which side of the
  moving model is the front in a capture before choosing the axis.
- A NavigationAgent3D reports `target`, `target_distance`, `path_size`,
  `path_index` and, for a cached path, `final_position`. Sampling never
  requests a new path. Changing the goal clears the path until the next
  query. Read `navigation_status` alongside the body's measured travel.
  `reached` uses the agent's own flag. `unreachable` means the cached path
  ends outside the goal tolerance. `following` means the path ends in range,
  even if the actor has stopped. `no_path` can mean no goal, no query yet
  or an empty route. An agent without a 3D parent reports `unavailable`.
  Set `stuck_distance` to measure the agent's parent during uninterrupted
  `following`. Check `pursuit_elapsed` in seconds and `pursuit_distance`
  in world units. `pursuit_stalled` means travel was at most the threshold.
  Intervals restart after a processing interruption, loss of the route or
  replacement of the agent or parent. A deliberate wait can also register
  as stalled. Compare open and crowded approaches with contact and attack
  observations before diagnosing a blockage.
- An AnimationPlayer reports `playing`, assigned `animation`, `length` and
  playback `speed`. Its `position` is clip time in seconds while playing
  and null when paused or stopped. An unassigned clip has null length.
  Idle-mode playback reflects the last idle update before the sample.
- An AnimationTree reports `active`. For an active root state machine,
  look for `state` and `state_playing`. Reading the playback parameter
  can refresh a dirty parameter cache. Nested machines are not inspected.

## Automated 3D playtest checks

Add `checks_3d` to a `game_run` to get a verdict alongside the raw samples.
Choose one or more sections.

- `movement` takes `model`, `player`, `walk` and `idle`.
- `camera` takes `subject`.
- `pursuit` takes `target`, `reach` and `actors`, a list of one or two
  `{body, agent}` pairs.

The fields above are required. Pursuit also accepts an optional `hits`
property name. Unknown fields are refused. Use a single noninteractive run that ends on its
duration. `until`, groups, interactive play and `game_run_template` do
not support this option. Leaving `checks_3d` out changes nothing.

Each section judges the whole `at` schedule of the sampler it reads, so
give that sampler 3 to 8 times on distinct physics frames. Leave time
for an input change to settle before sampling.

The examples use an imaginary `res://grove.tscn`. A ranger walks toward
a wall a few seconds ahead while an orbit camera follows. Two animals
head for a shrine.

```json
{"scene":"res://grove.tscn","duration":6,"timeline":[{"t":0.5,"action":"move_forward"},{"t":4,"action":"move_forward","pressed":false}],"motion_3d":{"at":[1,2,3,3.5,5,5.5],"nodes":["Ranger/Model","Ranger/Model/AnimationPlayer"],"forward_axis":"-z"},"view_3d":{"at":[1,3.5,5.5],"nodes":["Ranger/Model/Body"],"clearance":true},"checks_3d":{"movement":{"model":"Ranger/Model","player":"Ranger/Model/AnimationPlayer","walk":"locomotion/walk","idle":"locomotion/idle"},"camera":{"subject":"Ranger/Model/Body"}}}
```

```json
{"scene":"res://grove.tscn","duration":8,"motion_3d":{"at":[0.5,2,4,6,7.5],"nodes":["Wolf","Wolf/Agent","Fox","Fox/Agent","Shrine"],"stuck_distance":0.05},"physics_3d":{"at":[0.5,2,4,6,7.5],"nodes":["Wolf","Fox"]},"checks_3d":{"pursuit":{"target":"Shrine","reach":1.5,"actors":[{"body":"Wolf","agent":"Wolf/Agent"},{"body":"Fox","agent":"Fox/Agent"}]}}}
```

- **Movement** reads `motion_3d`. List the model and its AnimationPlayer
  in `nodes` and set `forward_axis` to `"-z"` or `"+z"`. Confirm the
  model's front in a capture first, because a wrong axis makes a correct
  walk look reversed. `walk` and `idle` are two different clip names that
  play forward. Use an AnimationPlayer playing directly at a constant
  speed. An AnimationTree can leave the player without a readable clock.
  A name can be `library/clip`. Plan the input so the
  samples cover three phases. Walk in a straight line long enough for two
  samples of real travel. Keep holding the input against a wall. Then
  release and rest for two more samples. Travel should face the way it
  moves and play the walk clip. A model that stays put should play the
  idle clip. In both cases the clip position has to advance between
  samples. Avoid sampling exactly a whole number of loops apart. The
  same clip position cannot prove progress. Allow up to 0.1 seconds of
  drift in playback, including wraps.
  A straight interval needs at least 0.5 m of horizontal displacement,
  at least 90% of the path length, with a facing dot of at least 0.999
  between its ends. The facing dot along travel must reach 0.7. More
  than half the distance travelled backward flags a reversal. Rest
  requires under 0.02 m of horizontal displacement and under 0.05 m of
  total travel. A run needs both a settled walk and a settled rest.
- **Camera** reads `view_3d`. Set `clearance` to true and list the
  subject mesh in `nodes`. At every sample the subject must be wholly in
  view, with no frustum clipping and no near-plane cut through it or
  other geometry. Its bounds must span less than 90% of the viewport's
  width and of its height and cover less than half the screen area. No
  more than half of its occlusion samples may be blocked. Sample while
  moving, while backed against cover and after input stops. An `occluded`
  finding gives the ray counts `blocked` and `samples` and up to nine
  distinct nearest mesh paths in `blockers`.
  `first_frame` and `consecutive_samples` identify the current sequence
  of majority-blocked views, even if the blockers change. A clear,
  half-blocked or unmeasured view breaks the sequence. The check cannot
  tell what happened between samples.
- **Pursuit** reads `motion_3d`. List each actor's body and
  NavigationAgent3D and the target in `nodes`, and set `stuck_distance`.
  Each agent must be a direct child of its body. Keep the target within
  0.3 m horizontally of its first sampled position. Use a positive
  horizontal `reach` in world units up to 1e9. By default each actor must start
  outside reach while following a route. The destination and cached
  endpoint must be within reach plus 0.3 m of the target while following.
  At the deadline each body must be within reach of the target's final
  position.
  Waiting once inside is fine. With two actors, also request `physics_3d`
  at the same times with both bodies in its `nodes`. Use characters or
  rigid bodies with complete contact reporting. Contact on both final
  samples while still outside reach indicates possible teammate blocking.

  To catch an actor striking cover within reach, set `"hits":"hits_landed"`
  in `pursuit` and request a probe such as
  `{"path":"Wolf:hits_landed","at":[0.5,2,4,6,7.5]}` for each body.
  Use the same property name on each actor. Count damaging hits on this
  target only. Actors may now start in reach, including before they have
  a route. Each counter must increase between the first and last motion
  samples. A body in range with an unchanged counter fails with `no_hits`.
  Missing, duplicate, negative, fractional or decreasing counts at the
  motion frames give `invalid_hits`. A measured failure to reach the
  target still fails the check. Keep probed bodies alive through the
  final frame, when the player reads every probe. A single hit anywhere
  in the interval counts. Start sampling at the position under test,
  allow time for cooldowns and compare health with a clear approach.

The result gains a `checks_3d` report with only the requested sections.
This example needs a better camera sample.

```json
{"checks_3d":{"passed":false,"movement":{"status":"passed","findings":[]},"camera":{"status":"incomplete","findings":[{"code":"occlusion_unknown","node":"Ranger/Model/Body","frame":210,"message":"No occlusion ray reached the subject, so its line of sight is unknown."}]}}}
```

Each section has a `status` of `passed`, `failed` or `incomplete` and a
list of `findings`. A finding gives a `code`, the `node` and `frame` it
concerns and a `message`. `failed` means the samples show a problem.
`incomplete` means the evidence could not support a verdict, for example
a missing motion sample, a run that ended early, too few usable samples
or a truncated result. A missing camera subject is a measured failure.
Run-wide findings use node `.` and frame `-1`. Reported errors, warnings,
failed calls and diagnostic log lines prevent a pass. The report keeps
observed defects even when diagnostics make the run incomplete. Request
`log_limit_bytes` to include shutdown output that may arrive after the
debugger disconnects. Top-level `passed` is true only
when every requested section passed. Treat `incomplete` as unfinished
work. Fix the request or the scene and run again.

A pass covers only what the samples measured. Add probes for health,
damage, attack counts or score to confirm that a fight or objective
really happened. Watch GPU captures to judge how the movement, camera and
chase feel. Still check the run's errors, warnings and `ended_by`.

## 3D navigation

Start with a local `NavigationRegion3D`. Place the floor meshes under it
so Redot can parse their geometry. In a new project send these arguments
to `resource_create`, `scene_build`, `navigation_bake_3d` and
`navigation_path_3d` in order.

```json
{"path":"res://floor.tres","class":"BoxMesh","properties":{"size":{"type":"Vector3","text":"Vector3(12, 1, 8)"}}}
{"path":"res://walk.tscn","nodes":[{"name":"Walk","type":"NavigationRegion3D"},{"name":"Floor","type":"MeshInstance3D","properties":{"mesh":{"resource":"res://floor.tres"}}}]}
{"scene":"res://walk.tscn","node":"."}
{"scene":"res://walk.tscn","node":".","start":[-4,0.5,0],"end":[4,0.5,0]}
```

`navigation_bake_3d {scene, node, save?}` creates a built-in NavigationMesh
using defaults or the region's current bake settings. To customize agent
radius, slope or geometry parsing, first assign a NavigationMesh with those
settings. The bake replaces the region's reference in one undo step and
leaves the original resource untouched. Only the root-node-children source
mode is supported. Empty or unwalkable results are refused. Re-bake after
changing the geometry. The bake is synchronous. Split large levels into
regions. The limits are one million parsed vertices and triangles each,
16,777,216 horizontal grid cells including the border allowance, and 8,191
vertical layers. Use at most 127 cells of agent radius and 12 vertices
per polygon. The region needs an invertible transform.

`navigation_path_3d {scene, node, start, end, tolerance?}` opens the scene
and queries its current mesh, including an unsaved bake. Use world-space
`[x,y,z]` points near the walking surface. Check `reachable` before using
the returned `path` and `distance`. Redot can return a partial path toward
an unreachable island. For a nonempty path, `start_error` and `end_error`
measure each endpoint's distance from its request. The default tolerance
is 0.5 world units. Zero requires exact endpoints. Allow for the height
offset from baking. If unreachable, `reason` is `no_path`, `partial` or
`off_mesh`. Increasing tolerance cannot complete a partial route.

The query isolates one enabled region with at most 500,000 polygons.
It uses the project's map defaults and excludes other regions, links
and dynamic avoidance. If `cell_mismatch` is true, the default map uses
larger cells than the mesh on at least one axis, which can affect edge
connections. Save the scene before using `game_run` to check the
game's full navigation map. Wait for the map to synchronize before asking
for a path in game code.

## Keeping source and artifacts (Windows)

Save all edits and collect job results before delivery. A new project has no
original folder for bridge handoff. These tools never write to a source project.

1. Call `project_snapshot {}`. Keep the returned snapshot hash and files map.
   The snapshot stores the saved bytes and their relative names in this session.
   It survives a restart until the session is cleaned or reset.
2. Call `project_materialize {snapshot, name}` to create an editable folder,
   or `project_package {snapshot, name}` for a source ZIP. Supply the hash from
   step 1. Later changes to the workspace do not change the snapshot.
3. For a playable ZIP, use `project_package {export_id, name}` immediately
   after project_export. Supply exactly one of snapshot or export_id.
4. For loose files use `artifact_collect {artifact_id, name}`. Use the
   game_run run_id for PNG screenshots and WAV audio, project_export export_id for build
   files, or addons_adapter_record staging ID for recordings.json without
   fixture blobs. Collect before switching or restarting the editor.

The launcher chooses the delivery root (--delivery-root or deliveries under
the data root). Supply one visible name without a path. Packaging adds .zip.
Existing destinations are refused. The tools return a path and a map from
relative filenames to SHA-256 hashes, plus the ZIP hash when applicable.
The last three tools require external_side_effects. Confirm the output path
before cleaning the session. Delivered folders and archives survive rah clean.

Each delivery supports up to 4096 files, 256 MiB per file and 2 GiB total.
RAH skips editor caches, version control metadata and common credential names
such as .env, export_credentials.cfg and signing keys. Check the file list and
review content before sharing. Arbitrary embedded secrets cannot be detected.
Linked inputs and modified snapshots or artifacts are refused.

### Visual regression checks

Use `artifact_collect` to compare a new run with an approved delivery.
Capture the same scene, inputs, viewport, physics rate and screenshot
times on each run. For multiplayer, use a separate baseline per player.

1. Run `game_run` in GPU mode with `"screenshots":{"at":[0.5,1]}` and
   a duration of at least one second. Collect the result with
   `{"artifact_id":"<run_id>","name":"menu-approved"}`.
2. Inspect the PNGs. Save the returned `screenshots_sha256` alongside
   the baseline name and test inputs. The hash covers the frame names
   and PNG hashes. Audio and comparison files are excluded.
3. Replay the test and collect the new run under a fresh name.

```json
{
  "artifact_id": "<new_run_id>",
  "name": "menu-candidate",
  "compare": {
    "baseline": "menu-approved",
    "sha256": "<approved screenshots_sha256>",
    "tolerance": 0,
    "max_changed_pixels": 0
  }
}
```

Check **`comparison.passed`**. A completed comparison publishes the
candidate and `comparison.json` even when the visual check fails. Files
match by capture filename, which encodes the physics frame and capture
index. A missing, unexpected or resized frame always fails. A missing
baseline folder, changed baseline hash or unsafe path fails the call
without publishing a candidate. The approved folder remains unchanged
and can be reused across editor restarts with the same delivery root.

Both limits default to zero. A pixel counts once if any 8-bit RGBA
channel differs by more than `tolerance` (0 to 255). Each frame may
have up to `max_changed_pixels` such pixels. Per-frame results include
`status` (`identical`, `tolerated`, `changed`, `size_mismatch`, `missing` or
`unexpected`). For equal dimensions, inspect `max_delta`, `changed_pixels`
and, where applicable, `bounds` as [x, y, width, height] from the top left.
A failing pixel comparison marks changes in magenta over a dimmed
grayscale candidate in `diff-frame-*.png`.

Compare up to 128 frames per set. Each decoded PNG is limited to
16,777,216 pixels and 80 MiB of encoded data. The combined budget is
536,870,912 pixels. Use shorter capture schedules for large viewports.

### Checked Windows delivery

Use `project_package` with `verify: true` on a trusted project. This requires
the portable launcher with `--template-config` and `--template-python`, plus
`external_process` and `external_side_effects`. The default remains an exact
ZIP of the snapshot or export with hash checks only.

Checked packaging includes four bundled Redot notices under `third_party/Redot`
when missing. It never replaces an existing notice or edits your project.
Windows player ZIPs also include project credits pinned at export under
`third_party/` outside the Redot folder. Recognized filenames are LICENSE,
LICENCE, NOTICE, COPYING, COPYRIGHT and AUTHORS with no extension or a
`.txt` or `.md` extension. Re-export if any of those files have changed.
The verifier inspects the staged ZIP for local account and machine names,
absolute paths, development files, unexpected Windows payloads and incorrect
notices. It checks ZIP members, including nested ZIPs, before publication.
For source it imports a fresh copy, validates scripts and re-exports the
`Windows Desktop` preset. This runs project code with your permissions.
Use a saved, unsigned preset and allow time for a cold import.

Check `added_notices`, `sha256` and `verification` in the receipt. For a matched
pair, verify the Windows ZIP first. Pass its `verification.pack_sha256` as
`expected_pack_sha256` with `snapshot` and `verify: true` on the source call.
Publication requires an identical cold rebuild. Look for
`verification.matched_pack_sha256` on success. Without a pin, each ZIP is
checked independently. On `pack_mismatch` inspect pack entries and re-export
from the extracted source in a clean session before handing off the pair. On
`verification_failed`, examine the findings in the error details. Correct
the source, take a new snapshot and retry. No ZIP is published on failure.
`verification_unavailable` means the portable setup is missing. Review
third-party permissions and credit requirements separately. Byte scans can
miss secrets and compressed or encrypted data inside other formats.

Sandbox editors use the CPU encoders for S3TC and BPTC imports in both
data and GPU mode so a fresh import can match the headless verifier.
This may slow imports. It leaves project settings and existing caches
unchanged. For textures cached by an older release or an editor outside
the sandbox, start from a fresh copy of the source or reimport the
textures before exporting and checking the pin.

## Switching projects

Read `host_info.project_alias` and `host_info.projects`. Call `project_switch` with
`{"project":"game"}` for a configured alias, or use `"initial"` to return to the
startup project. Only aliases selected by the launcher are available. Wait for the
result before sending other calls. Check the returned host information and refresh
`tools/list`, since the new project may have different add-ons.

Save or discard unsaved changes and collect job results first. Switching keeps the
session name and mode. Each project keeps its own saved files, transactions and
handoff state. Returning reopens that workspace. Editor undo history, open scenes,
job handles and add-on enablement reset. Selecting the active alias leaves it alone.
If startup fails, the original project stays active.

## What the sandbox is

The sandbox is the real Redot editor, built from official Redot source at a release tag
plus the RAH module. It runs as a process that you do not see. In data mode it runs with
`--headless` and the dummy renderer, so it has no window and draws no pixels.

Three things matter:

- **It works on a copy.** The sandbox opens a workspace, which is a copy of the person's
  project. It never opens the project itself.
- **It has its own user data.** Editor settings, `user://`, caches, temp files and the
  debugger port belong to the sandbox. The person's editor and other sandboxes share
  none of it.
- **It is a real editor.** Operations use the editor's own code. The result should match
  what the editor's button would give. This is why you must use only what this Redot
  build has: ask the build (`class_docs`), not your memory of Godot.

The parts around it:

| Part | What it does |
|---|---|
| Launcher (`rah`) | Started by your MCP client. Makes the workspace, starts the sandbox, relays MCP, restarts the sandbox if it stops. |
| Sandbox | The RAH editor build. Serves the tools. |
| Bridge add-on | Hands workspace changes back to the person's editor, with conflict checks and restore points. |

Your client talks only to the launcher, over stdio. The launcher talks to the sandbox over
a local socket on 127.0.0.1 that needs a per-session token. You never see either.

## Handoff

Save the sandbox work, then call `handoff_prepare` to review added, changed, deleted
and moved files, bounded text diffs, and per-key project settings. `settings_set` sets
sandbox settings through transactions; new keys need `create: true`, and null erases.

The person enables the bridge add-on in their own editor. `handoff_status` reports its
availability, version compatibility and recorded restore points. `handoff_apply` is
destructive: the bridge checks the entire handoff before writing anything. A successful
`applied` result includes a `restore_id`; `handoff_revert` asks the bridge to restore it.
The origin baseline advances after apply, so prepare then shows only newer work.

Only keys set through `settings_set` are handed off; review `skipped_settings` for other
project-setting changes. Input action events allow only `InputEventKey`, `InputEventMouseButton`,
`InputEventJoypadButton`, `InputEventJoypadMotion` and `InputEventScreenTouch`, with
documented input properties. Supplied text with `script`, `resource_*`, object-valued
properties is refused before sending. Constructor tokens
`Resource(`/`SubResource(`/`ExtResource(` are refused only outside quoted strings.
Other setting values must be object-free. Sidecars have their own entries and origin hashes. Large files stage in
chunks before apply; apply requests carry no file contents.

`bridge_unavailable` means discovery or connection failed, or proof verification failed
(`detail: proof_failed`); enable/restart the person's bridge. The token is sent only
after a fresh nonce proof succeeds. `version_mismatch` needs matching integral release
versions and commit hashes; a missing or `unknown` hash permits a match with a warning.

`refused` lists paths and reasons. The person must resolve `conflict` or `external_change`
by reviewing newer disk/settings edits; save or close work for `unsaved`, `open_scene`,
`open_resource`, `open_script` or `unknown_editor_state`; review dependent resources for `dependent`;
remove links for `link`; rename case aliases in the editor for `case_conflict` or an
unsupported case-only rename. `sidecar_missing` needs the matching explicit sidecar
entry. `unsupported` also covers export presets, protected paths, CSV translation,
import scripts and recognised save-to-file parameters; import those in the editor.
Other custom importers' extra outputs are not detected. `invalid` means the request or staged data needs
correction. A refusal at check time writes no project changes. A mid-apply
`changed_during_apply` attempts to roll back the actions already performed; the rollback
can be incomplete, so check `rollback.complete` and tell the person if it is false. No sandbox tool sends force.

`applied_with_warnings` still applied: inspect `overwritten_during_apply`, `stale_tab`
and `restart_recommended` with the person. Dirty buffers are not reloaded. `finishing`
means the write/scan/reload phase has not recorded its final outcome: the pending record
stays, the origin baseline does not advance, and final warnings are not known yet. Call
`handoff_status` later; a subsequent apply or revert also reconciles pending work first.

`not_applied` means an apply received a 4xx or 503 rejection, or reconciliation found no
record of its id while the bridge was ready and not busy, after the saved request
deadline plus 30 seconds. Nothing was applied by that
request, and its pending record is cleared. Review the rejection before a new handoff.
`failed` may leave partial work: retain `restore_id` and inspect `rollback.failed`.
`rollback.complete` is authoritative only when every planned path, including the action
that failed or was in progress, was checked against its before hash and ends at its
before state. A restore-point state alone never proves a complete rollback.

`unknown_outcome` means apply may have happened. Once the bridge is back, call
`handoff_status` to reconcile by `handoff_id`; never blindly repeat the handoff. If the
bridge is gone, ask the person to inspect their project and restore points before
continuing. Every available restore id is retained, including if local bookkeeping
failed. Status reports final bridge warnings in session history. Outcome records may be
`refused` or `failed` without a restore id; restore-point states include `finishing`,
`complete`, `incomplete`, `reverted` and `partially_reverted`.

After a crash, restart the person's editor with the bridge enabled, call `handoff_status`,
and inspect its incomplete/partial restore points. The person can revert those points
and retry a partial revert after fixing the reported failure. Keep restore copies and
recorded temporary/aside files; unrecorded leftovers are reported, never deleted by the
bridge. A missing or corrupt restore copy must be recovered before revert can proceed.
Revert refuses newer edits. If the person chooses force there, later edits are replaced
but saved as `pre_revert_restore_id`, which can itself be reverted. Settings can be
restored by key instead of exact bytes (`settings_restored_by_key`).

Checks cannot detect unsaved work in external editors or in a second editor on the same
project. Only one bridge starts per project; another editor warns and keeps its bridge
off. Save or close work in those editors before handoff. Stock Redot cannot determine
all unsaved inspector-resource state; it conservatively refuses the resource currently
being inspected, while the RAH build additionally queries its unsaved state. Text-tab
refusal exists, but constructing those tabs has no script API for automated testing.

Tool code can run during scene reloads and later restarts after handoff. A changed
`@tool` script used by a clean open scene, or an add-on script change, prevents that scene
reload and warns `restart_recommended`; review the code before restarting. Concurrent
saves, crashes, disk failures and importer side effects still need person review.
The sandbox is not an OS security boundary: project plugins and `@tool` code run with
the person's rights. Use the person's own trusted project.


### Pending handoff recovery

`handoff_status` and the next handoff call reconcile pending applies and reverts from
`list`. A missing apply clears as `not_applied` only when the bridge is ready and not
busy and the saved request deadline is more than 30 seconds old. Older records without
a deadline remain pending conservatively. `finishing` retains pending work. A reverted
point restores the origin and marks history reverted; a partially reverted point updates
history and keeps origin until a full revert succeeds. Local bookkeeping failures retain
the pending record so another status call can finish them safely. If the bridge is gone,
ask the person to inspect their project before another handoff.


## Live mode

Live mode edits the scene the person has open in their own RAH editor, one undo step per
call, so they watch the change happen and can undo it. It is **RAH editors only**: a stock
Redot editor has no live endpoints, `live_status` reports `supported: false`, and
`live_call` answers `unsupported` (`reason: "stock_editor"`). In stock Redot, use handoff.

Two tools, both for the sandbox, both needing the person's editor open with the bridge
add-on (0.4.0 or later) enabled:

- **`live_status {call_id?}`** (read-only). Reports whether live mode is `supported`, the
  `bridge` facts, the `current_scene`, the `open_scenes` (`path`, `current`, `unsaved`), the
  current scene's undo history (`scene_history`: action names, `position`, `unsaved`) and the
  live `tools`. It also names this editor run (`bridge_instance_id`) and what its outcome
  ring keeps (`ring`: `capacity`, `count`, `oldest_seq`, `latest_seq`). With a `call_id` it
  reports `outcome`: `{found: true, ok, error, code, reason, rolled_back, seq, fingerprint, bridge_instance_id, reply}` with the exact
  recorded answer of a call that reached the editor, success, refusal or failure alike, or
  `{found: false, ambiguous: true, status: "unknown", evicted}`. `live_status` only observes;
  it never runs or repeats a call.
- **`live_call {tool, arguments, call_id?}`**. Runs one tool in the person's editor and
  returns `{call_id, tool, result, live}`. `live` says what happened to the person's scene:
  `{scene, changed, history, history_id, action, version_before, version_after, unsaved}`.

Rules (each is enforced in the person's editor, not just here):

1. **One call, one undo action, never saved.** An omitted `save` is `false`; `save: true` is
   refused (`unsupported`, `reason: "save"`). The scene is marked unsaved and the person
   saves it. A call that makes no action, two actions, an action that merged into the
   person's, an action that left the scene looking saved, or that wrote a file is taken
   back (`edit_failed`, `reason` `multiple_actions`, `merged`, `not_marked_unsaved`,
   `disk_write` or `deferred`) when the editor can do so.
   The file check follows indexed and cached dependencies, including imported models
   and binary resources. A known UID takes precedence over its stored fallback path.
   In saved `.gd` files it resolves literal `extends`, `uses` and `preload()`
   paths relative to the script. Literal paths in `load()` and
   `ResourceLoader.load_threaded_request()` start at the project root.
   For named bases and traits in `extends` and `uses`, it looks up
   the first name in the editor's global script registry. If there is no match,
   `extends` also checks singleton autoloads configured with a project `.gd` path.
   For example, `extends BrushKit.Surface` follows the script for `BrushKit`.
   Changes since the editor's last scan, computed paths and unsaved script text
   can escape this check.
   It compares files and their `.uid` and `.import` sidecars at the
   start and end of the call. An outside change during the call can also trigger
   `disk_write`. Check `rolled_back` for the editor state and
   inspect the changed files separately. Live rollback leaves disk contents alone.
2. **Current scene tab only.** The target scene must be the scene tab the person is looking
   at. A scene that is not open is `not_open` (`reason: "not_open"`); one open in another tab
   is `not_open` with `reason: "not_current"` and `current` naming the scene to edit; no scene
   open is `reason: "no_scene"`; a scene with no file yet is `reason: "unnamed_scene"`. A live
   call never opens a scene, switches tabs or loads a scene from disk. To edit another scene,
   ask the person to switch to it.
3. **Core editing tools that run no project code and load nothing from disk.** Live tools
   are the reads `scene_list_open`, `editor_history`, `node_get_property`, `property_list`
   (node form), `animation_keys`, `sprite_frames_info`, `sprite_art_preview`, `tileset_info`,
   `tilemap_cells`, `project_info`, `settings_get`, `class_docs`, `file_list`, `scene_read`,
   `guide` and `known_issues`, and the edits `node_add`, `node_rename`,
   `node_reparent`, `node_delete`, `node_duplicate`, `node_change_type`, `node_set_property`,
   `resource_set_property` (a sub-resource built into the current scene), the animation key
   tools, the sprite art and SpriteFrames tools, the TileSet tools (a TileSet built into the
   current scene), `tilemap_paint`, `tilemap_paint_terrain`, `editor_undo` and `editor_redo`. Each
   declares the `live` context in `tools/list`; no other tool does (`host_info` also carries it,
   because the bridge asks it whether the editor speaks live mode, but it is not a live tool and
   `live_status.tools` does not list it). Reads that read files see the saved files, not the
   person's unsaved edits: `scene_read` answers only for a scene the editor already holds
   loaded (otherwise `unsupported`, `reason: "not_cached"`), takes it from the resource cache
   and never loads a file from disk; `class_docs` answers for the engine's built-in classes
   only (a project script class is `unsupported`, `reason: "project_code"`, and a search does
   not list it); `node_get_property`, `property_list` and `editor_history` see the live scene.
   Four rules keep project code out of the person's editor, and each refusal changes nothing:
   - **No `@tool` scripts.** A scene that holds a `@tool` script (on a node, or in a resource
     it stores) is `unsupported` with `reason: "project_code"` for every tool that reads or
     edits its objects; the editor would run that script. A script class or add-on custom type
     is not a `node_add` or `node_change_type` type either.
   - **No objects built from a value.** A value that would load a file (`{resource: path}`),
     build a resource (`{new: class}`) or parse into an object (`Object(...)`,
     `ExtResource(...)`) is `unsupported` with `reason: "object_value"`. Sheets and textures
     must be imported images.
   - **No loads from disk.** A resource is found among the open scene's own objects, never
     loaded from a file or taken from the resource cache's copy: a `.tres`, or a resource that
     only the saved file has, is `external_resource` or `not_found`.
   - **Tools that open or run project code stay in the sandbox:** `config_warnings` (it
     instantiates scenes and runs their `@tool` scripts), `resource_read` (it reads
     properties, which can run scripted getters), `script_validate` (the script language
     parses and preloads project scripts), `node_instance` (the instanced scene may hold
     `@tool` scripts), `node_attach_script` and `node_detach_script` (they run scripts and
     open script and inspector views). All six answer `unsupported` with
     `reason: "project_code"`: use the sandbox and hand the work off. `node_duplicate` of a
     node that is, or holds, an instance of another scene is the same refusal, because
     copying an instance loads the scene file.
   - **The Animation panel must already show the animation.** The animation key tools
     (`animation_key_insert`, `animation_key_move`, `animation_key_delete`) edit the animation
     the person's Animation panel is showing. When the panel shows another player or no
     animation, the call answers `not_ready` with `reason: "animation_panel_untargeted"` and
     changes nothing: opening an animation applies its pose to the scene's nodes, a change no
     undo step takes back, so live mode never opens one. Ask the person to select the
     `AnimationPlayer` and choose the animation, then call again; `animation_keys` (a read) needs
     no panel.
4. **Everything else is `unsupported`**, with `details.reason`: `files` (file operations,
   `node_save_branch`, `resource_create`, `import_set_options`, `settings_set`, new scripts),
   `save` (`scene_save`), `project_code` (above), `object_value`, `external_resource` (a
   `.tres` or `.res`: its history and its save are not the scene's), `resource_history`,
   `global_history`, `addon` (add-on, generated and compiled tools), and `not_live`
   (everything else, such as `scene_open`, `game_run`, `handoff_*` and `live_*`). Multi-file
   work goes through the sandbox and a handoff.
5. **The person's own actions stay theirs.** `editor_undo` and `editor_redo` step only actions
   a live call made. The editor watches its undo history: any change that is not a live call's
   (a new action, an undo or redo, an Inspector edit that merged into a live action, a replaced
   redo branch) makes every earlier live action the person's, and the steps answer `conflict`
   with `reason: "person_action"` and the action's name. A live write never erases the
   person's undone edits: while the person has redo steps in any history, it is refused up
   front as `conflict` with `reason: "redo_stack_present"` (and `history` naming where), and
   nothing changed. Redo steps that live calls made and undid may be replaced by a new live edit.
6. **A busy editor refuses.** `busy` (`reason`: `in_flight`, `filesystem`, `committing`,
   `drag`, `mouse`, `dialog`, `text_focus`, `scene_change`, `exiting`, `handoff_finishing`) means
   the person is in the middle of something or another call is running. The editor looks at
   every window (a detached Script Editor, a dialog, a floating panel), not only the main
   one. Wait, then try again; nothing happened.
7. **A handoff and a live edit exclude each other.** While a live edit is unsaved, a
   `handoff_apply` that touches that scene is refused as `unsaved`; the person saves or
   undoes first.

Reading the answers:

- **`unknown_outcome`** means the request left but no answer came back. The edit may have
  happened. Call `live_status` with the same `call_id`. `found: true` is the exact recorded
  answer (`ok`, `code`, `reason`, `rolled_back` and the whole `reply`), whether the call
  succeeded, was refused or failed: a failure can still have changed the scene (a `merged`
  edit, `rolled_back: false`), so read it. **`found: false` does not mean the call did not
  run**: the call may never have arrived, its record may have been evicted from the ring
  (`evicted: true`: it reached the editor), or the editor may have restarted (a different
  `bridge_instance_id`). Read the scene and its history (`editor_history`, `node_get_property`)
  to see whether the edit is there, then use a **new** `call_id` if you still need it. Repeating
  a `live_call` with a recorded `call_id` and the same arguments never edits twice: it returns
  the recorded answer with `replayed: true`. The same id with different arguments (two numbers
  that differ, however slightly, are different arguments) is `conflict` (`call_id_reused`), and
  an id the ring has evicted is `conflict` (`call_id_evicted`): it is never run a second time,
  however many calls came after it. The bridge keeps the last 64 outcomes, and remembers every
  evicted id, while the editor runs; it keeps every call that reached the editor and not only
  successes.
- **`bridge_unavailable`**: no editor answered (nothing was changed), or the request was
  refused before it ran (`reason: "not_applied"`).
- **`version_mismatch`**: `reason: "redot_version"` for another Redot release (whole
  numbers only: major, minor and patch must match exactly); `reason: "live_api"` for another
  live API; `reason: "rah_version"` for another RAH build or patch series (rebuild or update
  the person's editor so both match). Every request, `live_status` included, states the whole
  contract and the editor checks it before it looks at anything else. `unsupported` with
  `reason: "bridge_version"` means the bridge add-on is older than 0.4.0.
- A nested argument error is a tool error `bad_argument` with `reason: "schema"`, not a
  protocol error.

After the person saves live edits, the sandbox workspace still does not have them: live edits
live only in the person's editor. To work on from the saved state, hand off your sandbox work
first, then start a new session (or the person uses `rah serve --fresh`, which discards the
workspace and copies the project again; never use it while the sandbox holds unhanded work).

## First moves

1. Call `host_info`. Wait for `ready: true`. Note `redot.tag`, the build stamp
   (`rah_version`, `patch_series`) and `mode`.
2. Call `tools/list`. It is the real tool surface of this build.
3. Call `guide` for the preamble and section list, or pass `section` to read one part of
   this manual (`section: "all"` returns the full text).
4. Call `known_issues` before you diagnose anything odd. It lists engine and editor
   defects, with what you would see and what to do.

`host_info` also has a `docs` field: short hashes of the embedded guide and known issues,
and where `class_docs` gets its data from (`doc_data` or `classdb`, see the
Class documentation section).

## Sessions and workspaces

With the optional local update channel, call `host_info` before starting
work and after installing a build. The channel checks for upgrades on that
call and on tool discovery. Compare `build_id` with the release's module
digest. A tool count alone cannot identify a build. `upgrade_ready` checks
editor history, jobs and unsaved text in the script and shader editors.
Only the channel's final upgrade check also asks project plugins about
unsaved work, for each named open scene and then globally. A plugin can
therefore defer an upgrade even when public readiness is true. Keep
`_get_unsaved_status` fast and free of side effects. Save work first,
including any state the editor or plugins do not report. Collect job results.
An upgrade
reopens the same saved workspace. In-memory undo, open tabs and transient
run handles do not survive. Refresh the tool list after a change. See the
local update instructions in the client guide for other deferrals.

A **session** is one run of `rah serve`. It has an id.

- With no `--session`, the launcher makes a new id from the date and time plus a short
  random part.
- With `--session <id>`, it uses that id. If a workspace for that id already exists, it is
  reopened and not copied again. This is how a later run continues earlier work.
- Ids may contain only letters, digits, `-` and `_`.

A **workspace** is the session's copy of the project:

- It is made on first start. It copies every file except `.git`, `.svn`, `.hg`, `.rah`
  and the `.godot` folder. From `.godot` it copies only `imported`, so the first import is
  fast.
- It lives under the launcher's data root, outside the project. The person's editor never
  sees it. The layout is `<data root>/workspaces/<project id>/<session>/`, with
  `project/` (the workspace), `user/` (the sandbox's isolated user data) and `logs/`.
  The project id is a stable hash of the project's location.
- `--fresh` deletes the workspace and copies the project again. Any work in it is lost.
  Do not use it unless the person asks.
- One sandbox works on a workspace at a time. Parallel agents need parallel sessions.

`host_info` tells you the session id, the project name and the workspace location as the
engine sees it (`res://` root). Do not copy that location into published text.

Your changes stay in the workspace until `handoff_apply` sends them to the person's
editor bridge. Review them with `handoff_prepare` first. `rah clean` removes eligible
old workspaces; automatic cleanup conservatively keeps work with unhanded transactions.

The session also has a `state/` folder next to `project/`. It holds the transaction store
(see the Write calls section). It is outside the workspace and survives a sandbox restart.

## Data mode and GPU mode

| | Data mode | GPU mode |
|---|---|---|
| Status | Exists (default) | Exists (Windows) |
| Window | None (`--headless`) | Hidden: off the desktop, never focused, muted; dialogs and popups embedded in it |
| Renderer | Dummy | The project's renderer |
| Good for | Scenes, scripts, resources, settings, validation, data playtests | Previews, screenshots, GPU bakes, visual playtests |

`host_info.mode` says which mode the sandbox is in. A tool that needs real pixels, such as
`game_run` with `screenshots`, returns `mode_required` with `mode: "gpu"` in data mode,
unless the session was started with `--allow-mode-switch`; then the launcher restarts the
sandbox in GPU mode on the same workspace (files and transactions persist, unsaved editor
state resets, enabled add-on groups are restored). A switch is refused with
`mode_switch_blocked` for unsaved script or shader text or for running or uncollected jobs.
Save other changes before requesting GPU mode. Mode switching does not check undo
history or custom plugin state. Finish or cancel jobs and fetch each `job_result` before retrying.

In GPU mode, `game_run` results carry `focus` (whether any game window had desktop focus;
a game that pauses on focus loss behaves that way in these runs) and the warning
`native_window_shown` when the game shows a `force_native` window, which can appear on
the person's screen. The hidden windows have no taskbar button and no Alt-Tab entry.

All runs of the game from the sandbox are bounded (a duration and a wall-clock
timeout) and quiet (dummy audio): `game_run`, `game_run_template` and the release-parity
runs.

## The tools

The table covers read tools, write tools, undo and session controls.
The real editor runs the project's `@tool` scripts, including when `config_warnings`
instantiates a scene and `resource_read` reads properties. Any side effects stay in the
sandbox workspace. Use `tools/list` for the exact input schemas and annotations. This
table says when to use each one.

| Tool | Use it to |
|---|---|
| `host_info` | Check the sandbox is ready, and which build, mode, session and process you have. |
| `project_info` | Get the project's name, version, main scene, autoloads, input actions, enabled plugins and file counts. Start here on an unfamiliar project. |
| `settings_get` | Read project settings, by key or by prefix, and see which differ from their defaults. |
| `class_docs` | Look up a class, its members and its inheritance in this Redot build, or search class names. Use it before you use an API you are not sure of. |
| `file_list` | List the project's files with their type, uid and import state. |
| `scene_read` | Read a `.tscn` or `.scn` file: nodes, stored properties, groups, scripts, connections, instances. |
| `resource_read` | Read a resource file (`.tres`, `.res`, or an imported file) or one sub-resource: its properties, sub-resources, dependencies and import settings. |
| `script_validate` | Check scripts for errors and warnings, or check text you have not saved. |
| `config_warnings` | Get the configuration warnings the editor shows next to nodes in a scene (the yellow triangles). |
| `log_read` | Read the sandbox's recent log lines, optionally from a marker. |
| `log_mark` | Put a marker line in the log, so you can read what happened after it. |
| `guide` | Read this manual, or one section. |
| `known_issues` | Look up known engine and editor defects and their workarounds. |
| `scene_open` | Open a scene in the editor. Changes no files. |
| `scene_list_open` | List the open scenes, which one is current, and which have unsaved edits. Read-only. |
| `scene_save` | Save an open scene through the editor, with no dialog and with real save errors. |
| `scene_close` | Close an open scene. Refuses unsaved edits unless `discard: true`. |
| `node_get_property` | Read one live property, including unsaved edits, from an already-open scene. |
| `node_set_property` | Set one property on one node, through the scene's editor undo history. Saves by default. |
| `property_list` | Page the Inspector's editor-visible properties, script exports, dynamic properties, groups and revert values for a node or resource. |
| `resource_set_property` | Edit a resource or built-in sub-resource through Inspector undo; save its resource file or containing scene by default. |
| `resource_create` | Create a native, extension or global script Resource class and save it with a UID. |
| `import_set_options` | Merge importer options and synchronously reimport through the Import dock operation, including add-on importers. |
| `node_add` | Create a built-in, script-class or add-on custom node with editor semantics. |
| `node_instance` | Instance one or several scenes, with cyclic checks and editor undo. |
| `node_rename` | Rename a node and fix NodePaths and related animation tracks. |
| `node_reparent` | Move nodes with editor ownership, transforms and path fix-ups. |
| `node_delete` | Remove nodes and optionally related tracks; root deletion is refused. |
| `node_duplicate` | Duplicate nodes as the editor does (signals, groups, scripts, instancing, serial names). |
| `node_change_type` | Change node types, keeping changed properties, connections, groups and children. |
| `node_save_branch` | Save a branch as a new scene file and replace it with an instance. |
| `node_attach_script` | Attach an existing script, or create one from a template, with property carry-over. |
| `node_detach_script` | Detach scripts (custom types keep their base script). |
| `animation_keys` | List a player's animations, or one animation's tracks and keys. Read-only. |
| `animation_key_insert` | Key a node property like the Inspector's key icon: existing or new tracks, RESET and Bezier answers, one undo action. |
| `animation_key_delete` | Delete keys like Delete Selection. |
| `animation_key_move` | Move keys by an offset like dragging the selection; landing on another key needs `overwrite`. |
| `sprite_art_preview` | Preview what the Sprite2D editor's collision, occluder, Polygon2D and MeshInstance2D commands would trace from a sprite. Read-only. |
| `sprite_art_create_sibling` | Create CollisionPolygon2D or LightOccluder2D siblings from a sprite's opaque pixels, in one undo step. |
| `sprite_art_convert` | Replace a Sprite2D with a Polygon2D or MeshInstance2D traced from its opaque pixels. |
| `sprite_frames_info` | List an AnimatedSprite's animations and frames, and preview how a sheet would be sliced. Read-only. |
| `sprite_frames_add_from_sheet` | Append frames cut from a sprite sheet to an animation, like the Select Frames dialog. |
| `sprite_frames_animation_add` | Add a named, empty animation to the node's SpriteFrames. |
| `sprite_frames_animation_set` | Set an animation's speed or loop flag. |
| `tileset_info` | Describe a TileSet: tile size and shape, sources, patterns, terrains, and one source's tiles. Read-only. |
| `tilemap_cells` | List a TileMapLayer's used cells, its TileSet and whether it is enabled and visible. Read-only. |
| `tileset_atlas_add` | Add an atlas source made from a texture to a TileSet, like Add Atlas Source (the follow-up prompt is answered No). |
| `tileset_atlas_set_property` | Set an atlas source's name, margins, separation, region size or texture padding, like the atlas inspector. |
| `tileset_tiles_auto` | Create tiles in the opaque cells, remove the transparent ones or the ones outside the texture, like the Advanced menu. |
| `tileset_tiles_create` | Create tiles (or one larger tile) in an atlas source, like the Setup tool. |
| `tileset_tiles_remove` | Remove tiles and alternatives, like the Select tool's Delete. |
| `tileset_alternative_create` | Create a tile's next alternative and return its id. |
| `tilemap_paint` | Paint a TileMapLayer with the Tiles editor's paint, line, rect and bucket tools, a tile selection, a pattern or the eraser. |
| `tilemap_paint_terrain` | Paint a TileMapLayer with the Terrains editor's tools in connect, path or pattern mode, or erase. |
| `file_move` | Move files and folders like the FileSystem dock: sidecars and UIDs follow, dependents are rewritten, open scenes and settings updated. |
| `file_rename` | Rename a file or folder with the same fix-ups. |
| `file_duplicate` | Copy a file or folder; copies get new UIDs and imported files a new `.import`. |
| `file_delete` | Delete files and folders; refused while other files depend on them unless `force: true`. |
| `debug_read` | Read captured debugger messages with inclusive cursors and filters. |
| `debug_mark` | Mark a point in the session-local debugger ring. |
| `editor_history` | Read a scene's editor undo history (action names and position) and the editor's node selection. Read-only. |
| `editor_undo` | Undo one editor action in one scene. Saves by default. |
| `editor_redo` | Redo one editor action in one scene. Saves by default. |
| `transaction_list` | List the session's file transactions, newest first. Read-only. |
| `transaction_revert` | Restore file bytes from before one transaction, or from before all transactions after a point. |
| `addons_list` | Discover add-on groups, manifest state, stale pins and rescan warnings. |
| `addons_enable`, `addons_disable` | Show or hide an add-on tool group for this session. |
| `addons_manifest_draft` | Read the manifest framework and page candidate method signatures, docs and side-effect hints. |
| `addons_manifest_save` | Validate and pin accepted entries, then write an overlay in a transaction. |
| `addons_manifest_pin` | Explicitly pin valid active-manifest entries (shipped first, otherwise overlay) to current signatures in a transaction. |
| `addons_adapter_draft` | Read the verified adapter format and page an add-on's drivable controls and Tools menu items with their locators. Read-only. |
| `addons_adapter_record` | Record one add-on button operation on sample inputs in the replay sandbox and stage the result. A job; never touches your editor. |
| `addons_adapter_save` | Validate a staged recording and write the adapter (`adapter.cfg`, recordings, blobs, `.gdignore`) in a transaction. |
| `addons_adapter_verify` | Replay an add-on's adapter recordings and mark each op verified or mismatched. A job. |
| `check_invariants` | Run the invariant checker on scenes, resources or `project.godot`. Read-only. |
| `live_status` | Ask the person's RAH editor whether live mode works, which scene is current and what its undo history holds. Read-only. |
| `live_call` | Run one live tool on the scene open in the person's RAH editor: one undo step, never saved, current tab only. See Live mode. |

Never call a tool that is not in `tools/list`.

A typical way to learn a project: `project_info`, then `file_list` for the folders you
care about, then `scene_read` on the main scene, then `resource_read` and `script_validate`
for what it uses.

A typical way to change a scene: `node_set_property` with the default `save: true`, then
`scene_read` to read the result back from the file.

## Paths

Every tool that takes a file path follows the same rules.

- Only `res://` paths are accepted. `user://` paths and absolute file system paths are
  refused.
- Paths are simplified first. A path with a `..` segment is refused.
- Nothing under `res://.godot/` is accepted. Use the real files, not the editor's cache.
- A refused path gives a `bad_path` error. A path that is well formed but names no file
  gives `not_found`.
- `resource_read` also accepts the address of a sub-resource inside a scene or resource
  file: `res://file.tscn::<sub-resource id>`.

Before `scene_read`, `resource_read` or `config_warnings` loads a file, RAH walks its
dependencies without loading them, resolving UIDs and checking paths and filesystem links.
A dependency outside the allowed paths gives `bad_path`, naming the dependency and the
file that references it. Only paths reached through an import remap into
`res://.godot/imported/` are trusted cache paths. Import sidecars are checked too.

Results do not contain absolute file system paths. The only exception is the workspace
location that `host_info` reports.

## Values

Properties, settings and defaults in results all use one encoding.

- `null`, booleans, integers, finite floats and strings are plain JSON values. A
  `StringName` becomes a string.
- Any other value is an object: `{"type": "<Variant type name>", "text": "<text form>"}`.
  Example: `{"type": "Vector2", "text": "Vector2(100, 50)"}`. The text is the same form a
  `.tscn` file uses. `node_set_property` takes this object back as a value.
- Non-finite floats are `{"type": "float", "text": "inf"}`, or `-inf`, or `nan`.
- Arrays, and dictionaries whose keys are all strings, become JSON arrays and objects, and
  their elements are encoded the same way. A dictionary with other key types uses the text
  form unless it contains object references. In that case, reads return
  `{"type": "Dictionary", "entries": [[key, value], ...]}` in iteration order.
  Each key and value uses these same encoding rules. This is a read format only.
  The 4096-character limit below also applies to the compact JSON for `entries`.
- Packed arrays with more than 256 elements are not expanded:
  `{"type": "...", "size": n, "truncated": true}`. So is the text form of any value longer
  than 4096 characters. The marker tells you the size. The full value is in the file.
- A resource stored in its own file is
  `{"type": "Resource", "class": "<class>", "path": "res://..."}`. A built-in sub-resource
  uses its address as the path: `res://file.tscn::<id>`. A resource with no path at all has
  `"path": null`.
- Any other object is `{"type": "Object", "class": "<class>"}`.

## Paging

Tools that can return long lists take `limit` and `offset`, and return `total` and
`truncated`. If `truncated` is true, call again with a larger `offset` to get the rest.
The defaults and maximums are in each tool's schema description. A `limit` below 1 or
above its maximum, or a negative `offset`, gives a `bad_argument` tool error naming the
argument.

`log_read` pages with a sequence number instead: see the Logs and markers section.

## Errors

RAH has two kinds of error. They look different. Handle them differently.

### Protocol errors

A JSON-RPC response with an `error` object. They mean the request itself was wrong.

| Code | Meaning |
|---|---|
| `-32602` | Invalid params. The argument check failed. The message names the field. |
| `-32601` | Method not found. The sandbox supports `initialize`, `tools/list`, `tools/call` and `ping`. |
| `-32600` | Invalid request. Also returned if you call a method before `initialize`. |
| `-32700` | Parse error. The line was not valid JSON. |
| `-32603` | Internal error. The editor did not become ready in time, or the sandbox stopped during your call and was restarted. |

Argument checking is strict. The check refuses:

- an argument the tool does not declare;
- a missing required argument;
- an argument of the wrong type.

The error names the field. Fix that field and call again. Do not add extra arguments
hoping they will be ignored.

### Tool errors

A normal `tools/call` response with `isError: true`. The call was valid and the engine
could not do what you asked. The result text contains, in order:

1. the engine's error message;
2. a `details:` line with JSON, if the tool gave structured detail;
3. a `log:` block with every log line captured during the call.

Read all of it. If the first line says a script failed to load, the reason is usually
in the log lines after it.

The tools put an error `code` in the `details:` line:

| Code | Meaning |
|---|---|
| `bad_path` | The path was refused (not `res://`, a `..` segment, under `.godot`, and so on). The message names the argument. |
| `not_found` | The file, class, node, section or issue does not exist. For an unknown class, `details.suggestions` has up to 5 close names. For an unknown guide section, the error lists the sections. |
| `load_failed` | The file exists but could not be loaded. The log lines say why. |
| `bad_argument` | The arguments pass the schema but the tool does not accept them, for example neither or both of `keys` and `prefix` in `settings_get`. The message names the argument. |
| `not_editable` | A node or the Scene tree cannot be edited. `details.reason` is `foreign`, `inherited`, `internal`, `root` or `profile`. |
| `not_ready` | The editor is not ready for this call. Check `host_info`, then call again. |
| `unsupported` | The tool does not handle this kind of input, for example a script with an unknown file extension, or an imported scene that is not an inherited scene (`scene_open`). |
| `busy` | The filesystem is busy, or its scan did not finish within 30 seconds. A rejected call restores its file changes. Wait, then call again. |
| `invariant_failed` | A write call changed files that fail the invariant checker. The files were already restored. `details` holds the report. `scene_save` also gives this code, without saving, for a scene with nodes the save would drop. |
| `conflict` | Node tools can report cyclic instancing (`reason: cyclic`) or a unique-name collision (`unique_name_taken`). For `transaction_revert` with `id`, inspect `details.files` for later overlapping or dependent writes. Use `cascade: true` only if those writes should also be undone. |
| `unsaved` | A source change, close or revert would overwrite pending scene or resource edits. Save the affected edits and retry. Only `scene_close` and `transaction_revert` accept `discard: true`. |
| `save_failed` | The editor could not save the scene. The message is the engine's own. Any file changes from the call were rolled back. |
| `no_history` | `editor_undo` or `editor_redo` has nothing to undo or redo in that scene. |
| `store_failed` | RAH could not read or write the session's transaction store. |
| `rollback_failed` | A rejected write could not be fully undone. Do not continue. Report the call, the error text and the log. |

A successful call returns `isError: false`, a JSON text copy of the result and the same
data as `structuredContent`.

## Logs and markers

There are four places.

1. **In each result: `_meta["rah/log"]`.** An array of the log lines the editor wrote
   while your call ran. It is present on success and on failure. Read it after every call.
   Errors and warnings you did not cause but that appeared during the call are included.
   Lines from worker threads may be unrelated to your call.
2. **`_meta["rah/late_log"]`.** Present only when there are lines. These were logged after
   an earlier call returned, for example by deferred calls. They belong to that earlier
   call.
3. **The log ring, through `log_read`.** The sandbox keeps the last 5000 log lines. This
   is separate from the two above and does not change them.
4. **Log files on disk,** in `<data root>/workspaces/<project id>/<session>/logs`:
   - `launcher.log`: what the launcher did (start, connect, restart). The same lines
     go to the launcher's stderr with a `[rah]` prefix.
   - `sandbox-<n>.log` records the editor's stdout and stderr. Numbering starts at 1
     in an empty log folder. Each sandbox takes the next number after the highest
     existing log, even when a new launcher reopens the session.

If a tool result and a log file disagree, trust the log file: it is not filtered.

### Using the log ring

Each ring line has a sequence number `seq`, the text, whether it was an error, whether it
came from the main thread, and the time in milliseconds.

`log_read` takes `since` (a sequence number, default 0), `errors_only` (default false) and
`limit` (default 200, at most 2000). It returns `lines`, `next` and `dropped`.

- `since` is inclusive: lines with `seq >= since` can be returned.
- `next` is where the scan stopped. Pass it as `since` to continue the same query. With
  `errors_only`, it also skips non-error lines already scanned. Keep separate cursors for
  each filter.
- `dropped` counts lines lost to the ring before `since`. If it is not 0, you missed some.

The marker workflow, to see what one action logged:

1. `log_mark` with a `label`. It prints `RAH mark <seq>: <label>` to the log and returns
   `{seq}`.
2. Do the action.
3. `log_read` with `since` set to that `seq`. You get the mark line itself and everything logged after it.

`log_mark` is the only M1 tool that is not idempotent: every call adds a line.

## Scene and resource reads

`scene_read` reads the scene file's stored data. It never instantiates the scene, so it
does not run any of the scene's scripts.

- `properties` holds the **stored values only**, which is what the file records. For a node
  that is an instance of another scene, or that comes from an inherited scene, these are
  the overrides, not the full set of values the node has when it runs. A property that is
  not listed was not stored in this file.
- Node paths are relative to the scene root. The root is `"."`.
- For an instance, `instance` is the instanced scene's path. If the instance root has no
  stored type, `type` is the instanced scene's root type.
- `node` reads one subtree. `max_depth` limits how deep it goes (default -1, no limit).
  `properties: false` leaves out the property values and gives only the structure.
- The result also lists `connections`, `editable_instances`, `dependencies`, and for an
  inherited scene, `base_scene`.

To see what a node really looks like at run time, open the instanced scene and read it too.

`resource_read` reads a resource, loaded through the resource cache. RAH does not write the
resource. Reading its properties runs the project's `@tool` scripts as it would in the
editor; their side effects stay in the sandbox workspace.

- `properties` are the properties the resource stores, without the `resource_*` bookkeeping
  properties and the `script` property. `script` and `script_class` are given separately.
- `subresources` (default true) includes built-in sub-resources. `max_depth` (default 2)
  limits how deeply they nest.
- For an imported file such as a PNG, `import` shows the importer, the type and the
  import parameters from its `.import` file.

## Script validation

`script_validate` uses the script language's own validator. It gives structured errors and
the warnings that your project's warning settings allow. This is more than a syntax check.

- Give `path`, `paths` (at most 200) or `dir` (every script below it).
- The language comes from the file extension. An unknown extension is `unsupported`.
- Each error has `line`, `column` and `message`. If the error is in another file that the
  script depends on, `path` on the error names that file.
- Each warning has `line`, `end_line`, `code`, `name` and `message`.
- `functions: true` also lists the script's functions.

**Dry run with `source`.** With `path`, you can also pass `source`: the text of a script.
It is validated as if it were the file at `path`, and nothing is written. Use it to check a
change before you write it to the file. The file on disk stays as it was.
You can validate a script that constructs an inner class before attaching it
with `scene_build` or `node_attach_script`. You can also use the saved
class in `node_add`, `node_change_type`, `scene_build`, `resource_create`
or `resource_create_many`, or pass a quoted script path as `inherits`
when creating a new script. Save any previewed changes you want to use
first. Passing `source` does not replace the saved script.

Before validation, RAH checks literal paths in `extends`, `uses` and `preload(...)`
relative to the script's folder. It checks a literal first argument to `load(...)`
or `ResourceLoader.load_threaded_request(...)` relative to the project root.
A refused literal gives `bad_path`. This check skips named traits, computed
paths and threaded requests through aliases.

## Configuration warnings

`config_warnings` returns the warnings the editor shows for nodes, such as an `Area2D`
with no collision shape. Only nodes that have warnings are listed. `node` limits the check
to a subtree.

This differs from `scene_read` because the warnings come from live nodes. If the scene is
open in the editor, RAH uses that open copy. Otherwise it instantiates the scene the way the
editor does when it opens it, collects the warnings and frees the copy. Code that runs when
the editor opens a scene (for example `@tool` scripts) runs here too. Their side effects
stay in the sandbox workspace. RAH does not write the scene itself, and the call can be
slower than `scene_read`.

## Class documentation

`class_docs` answers from this build, so it is the source for what exists. Give `class` for
one class or `search` for a case-insensitive part of a class name, never both.

- A class result has its inheritance chain, methods, properties, signals and constants.
  `members` limits which members come back, and `include_inherited` adds inherited ones.
- `source` says where the text came from. `doc_data` is the documentation compressed into
  this build. RAH reads its own snapshot, so it never waits for editor documentation
  generation. `source` is `classdb` only when the class has no entry there; descriptions
  are then empty, while ClassDB still supplies the names, types and signatures.
- Global script classes (`class_name`) work too. The result gives the script path and base
  class.
- A `search` returns class names, with `total` and `truncated`.

If a class or method is not in the result, it does not exist in this build. Do not use it.

## Write calls

A write call is any tool that is not marked `readOnlyHint: true` in `tools/list`. Add-on
tools get the same treatment. Every write call is a **transaction**:

1. RAH waits until the editor's file system has finished any scan or import (up to 30
   seconds, then `busy`) and records the hash of every workspace file except `.godot/`.
2. The tool runs.
3. RAH finds the files that changed, including files you did not name. A scene save also
   saves other modified resources. It waits for filesystem scan/import so generated
   `.import` and `.uid` sidecars are captured in the same transaction.
   The scan wait is limited to 30 seconds. Stock's synchronous importer can block longer;
   the launcher's call timeout then restarts the sandbox and pending-call recovery records
   remaining changes as `interrupted`.
4. The invariant checker runs on changed scenes, resources and `project.godot`, plus
   transitive dependent resources (up to 500). `dependents_checked` lists those checked;
   `dependents_capped: true` means more dependents exist than the call checked.
   For native extensions such as `.mesh` and `.material`, automatic scans look for a
   Redot binary header. A write that damages an existing resource's header still fails.
5. If the checks pass, the old and new bytes are stored as one transaction. If they fail,
   or the tool itself returned an error, every changed file is put back to its previous
   bytes and no transaction is recorded.

What a successful write result adds:

- `transaction`: `{id, changed}`. The `id` is a whole number that goes up by one for each
  transaction in the session. `changed` lists the `res://` paths that were created,
  changed or deleted. It is `null` when no file changed, for example after `scene_open`
  or an edit with `save: false`.
- `new_warnings`: configuration warnings (the yellow triangles) in the changed scenes that
  were not there before the call, as `{path, node, warning}`. It is an empty array when
  there are none. They are information. The call still succeeded.
- `invariants`: the checker's report, `{valid, files}`, plus dependency coverage.
- `save_warnings`: errors or warnings logged during saving by scripts or plugins.
  These do not by themselves mean saving failed; actual saver or close errors return
  `save_failed`.

**`invariant_failed`** means the call changed files in a way that would leave a broken
scene or resource. Previous file bytes were restored and the rejected call records no
transaction. `details` has the report. Affected scenes that were already unsaved remain
open and appear in `details.stale_scenes`; their live state may still contain rejected
changes. Use `editor_undo` or `scene_close {discard: true}` to resolve them. Clean affected
scenes reload, including scenes that transitively instance changed files.

`script_write` and `shader_write` refuse a changed source with `unsaved` if
reloading it would overwrite pending scene or resource edits. This includes
scripts attached with `save: false` and new built-in resources. Save the
affected edits and retry with the same disk hash. An unsaved text buffer
on the source itself still gives `conflict`. With the correct hash, writing
identical saved text leaves the files and history alone.

When a script changes, RAH refreshes cached descendants and trait
consumers, then reloads affected clean scenes and resources. If you
restore a removed export before saving its owner again, the saved value
returns with it. Check `stale_scripts` for skipped buffers and scripts
that failed to compile. After an interface change, validate the affected
scripts and fix any errors before using them.

Reverts and rollbacks preserve unsaved script and shader tabs, listing their paths in
`stale_scripts` (in error `details` for a rollback). Their buffers may disagree with the
restored disk bytes. Save or explicitly discard/reload those buffers before relying on
them. A built-in buffer can also keep its containing scene in `stale_scenes`.

Changes made between calls, including outside writes and script side effects, are first
recorded as `external` transactions. They are revertable like ordinary transactions.
Both `transaction_list` and `transaction_revert` detect drift first, so listing history
alone records late async-handler writes and side effects from read-only tools.
After an interrupted call, recovery records its remaining file changes as an
`interrupted` transaction with `interrupted_tool`. Review `transaction_list` before
repeating or reverting a call. A truncated final transaction-log line is repaired with
a warning on restart.

After revert or rollback changes `project.godot`, `restart_recommended: true` means the
in-memory project settings may be stale. Restart the sandbox before further work.
This matters even when the snapshot matches the original. An export writes
`project.binary` from the live settings, so exporting before the restart can
produce a different pack from a cold rebuild.

Coroutine handlers without `long_running` return `unsupported`. RAH rolls back
their initial file writes. Writes made later by a rejected coroutine are recorded
as external drift before the next write call; history list/revert calls also detect
that drift. Long-running handlers use the job pipeline described under Add-on tools;
history reads during a write job leave its partial writes in that job's transaction.

Save callbacks in plugins or `@tool` scripts can open dialogs of their own (H7).
RAH cannot suppress those dialogs in general. If a call times out, the launcher restarts
the sandbox and recovery journals its remaining changes as `interrupted`; inspect the
history before retrying the save. Verified **button-route** adapter calls are better
protected: an editor dialog the recording does not answer is closed and the call fails
with `unknown_dialog`, a Windows watchdog closes a blocking OS message box, and each call
has its own shorter deadline (`rah_call_deadline`). These guards belong to the button
route; a method-route tool invokes the bound generated method directly, without them. A
blocking native dialog that survives all of that (for example `OS.alert` on another
platform) still ends in the deadline and a sandbox restart.

**The session's starting state** is the workspace once the editor is ready, after its
first scan and import, before your first write. Files the import made, such as `.import`
and `.uid` files, are part of it. `transaction_revert` with `to: 0` brings every workspace
file (except `.godot/`) back to exactly those bytes. See the Undo and revert section.

The transaction store is in the session folder, outside the workspace. It survives a
sandbox restart. Your writes change the workspace only. **Nothing reaches the person's
project until `handoff_apply`** through the enabled bridge.

### Invariant checker

Writes reject only new invariant violations, compared with recorded before-bytes by
check kind and subject. Pre-existing violations do not block edits; new files are
checked in full. `check_invariants` still reports all violations.

`check_invariants` runs the same checks without writing. Give `paths`: scenes, resources
(`.tscn`, `.scn`, `.tres`, `.res` and registered binary extensions such as `.material`
and `.phymat`) and `res://project.godot`. Each file in `files` has
`path`, `valid` and `errors`. The checks:

- the file reloads without cache and without errors;
- for scenes: every node has a reachable parent, unique names (`%`) are unique, and every
  connection ends at nodes that exist;
- every dependency and `uid://` resolves to a file;
- loading and saving again gives the same bytes. The comparison ignores UID attributes and
  line endings, because a test save in a temporary location cannot keep them.
  `byte_identical` says whether the original bytes matched exactly. For `.res` and `.scn`,
  two test saves are compared with each other.

The checker loads the file, so the project's `@tool` scripts may run.

## Editing scenes

Write tools take the scene they work on as a `res://` path (`scene`, or `path` for the
session tools). They open it if needed. They never use the editor's current tab. Only
`.tscn` and `.scn` scenes work. An imported scene (one with an `.import` file) is
`unsupported`: make an inherited scene from it first.

- `scene_open {path}`: returns `{path, already_open}`. No file changes.
- `scene_list_open`: returns `{scenes: [{path, current, unsaved}]}`.
- `scene_save {path}`: saves an open scene through the editor's own save code, with no
  dialog. If the save fails you get `save_failed` with the engine's message. It also saves
  other modified resources, and they show up in `changed`. If an external
  `.tres` or `.res` write fails, RAH rolls back the files and keeps the edits
  pending in the editor. Correct the write problem and retry `scene_save`
  before taking a snapshot or switching projects. A scene that is not open
  is `not_found`.
- `scene_close {path, discard=false}`: closes the scene. If it has unsaved edits you get
  `unsaved`, unless `discard: true`. Discarding drops the edits and leaves the file on
  disk as it was.

**`node_set_property {scene, node, property, value, save=true}`** changes one property.
`node` is a path relative to the scene root, and the root is `.`. Absolute paths and `..`
are refused. The change goes through the scene's editor undo history, as the inspector
does. An unknown or read-only property, and a value that does not fit the property's type,
give `bad_argument`. `name`, `script` and `owner` are refused; their errors name the
corresponding rename, script or reparent tool. Numeric values cannot become booleans, and
float-to-int conversion accepts only integral values. Internal children and nodes
inside non-editable instances give `not_editable`. A missing node gives `not_found`.
The result has `value`,
the property's value after the change, encoded as in the Values section.

**The `value` argument** is either:

- a JSON-native value: a string, number, boolean, `null`, array or object. If the type
  differs from the property's, it is converted only when the engine allows the conversion
  (for example an integer for a float property);
- the text form, `{"type": "Vector2", "text": "Vector2(100, 50)"}`. This is what the read
  tools return for non-JSON values. The `text` is parsed as in a `.tscn` file, and the
  result must have the type named in `type`. Object constructors are disabled in this text form;
- for a Resource property, `{"resource": "res://data.tres"}` loads through the editor cache,
  `{"new": "MyResource", "properties": {"amount": 3}}` creates a built-in resource, and
  `null` clears it. The native, extension or global script class must satisfy the property's
  resource hint. `properties` is optional and accepts the same values recursively.
  Project path checks apply to loaded resources and scripts. Node and NodePath properties
  retain their existing conversion rules.

**`save: true` or `save: false`.** By default, the edit is saved at once, so the call is
one file transaction. With `save: false` the edit only exists in the editor and the call
changes no file. `scene_read` reads files, so it will not show the edit. Use
`node_get_property {scene, node, property}` to read the live edited value; the scene must
already be open (`not_open` otherwise). `config_warnings` also uses the open copy. Call `scene_save` later to save it (that save is the
transaction). Until then `scene_list_open` shows the scene as `unsaved`, and `scene_close`
refuses it. If the sandbox restarts, the unsaved edit is lost.

## Resources and imports

**`property_list {scene, node, limit=100, offset=0}`** or
**`property_list {resource, sub_resource?, limit=100, offset=0}`** reads the live editor
cache. Use exactly one target form. `sub_resource` is the ID after `::` in a built-in
resource address. `properties` contains ordered `category`, `group`, `subgroup` and
`property` entries, with the enclosing names on each entry so pages retain context.
Each entry includes `name`, `type`, `class_name`, numeric `hint`, `hint_string`, named
`PROPERTY_USAGE_*` flags, `read_only`, `value`, `can_revert` and `revert_value`.
Values use the Values encoding; group markers have null values. Revert values use the
Inspector's calculation, including script callbacks and inherited/default values.
Only properties with `PROPERTY_USAGE_EDITOR` appear; group markers preserve structure.
Script exports and `_get_property_list()` properties are included. The usual paging
fields apply, with a maximum limit of 1000. Reading can execute project tool code.

**`resource_set_property {path, sub_resource?, property, value, save=true}`** edits a
`.tres` or `.res`, or a built-in resource in one of those files. For a resource inside a
scene, use `path: "res://scene.tscn", sub_resource: "Resource_id"`; the containing scene
is opened and saved. The Inspector records undo, including linked properties and add-on
undo hooks. The result includes `path` and the actual `value` after setting. Unknown,
read-only, `script` and `resource_path` properties give `bad_argument`, and so do
properties the Inspector hides (no `PROPERTY_USAGE_EDITOR`, such as `@export_storage`, or
disabled by the editor feature profile): only what `property_list` shows can be set. Imported resources
give `unsupported`; use `import_set_options` instead. `save: false` leaves only the
cached edit; it can be read by `property_list` and is lost on restart. File transactions
record saved bytes. Save errors return `save_failed` without a stock error dialog.
As in the editor, a failed save can leave an undoable cached edit. Inspect the value
with `property_list`, then undo it or retry saving after resolving the failure.

Use `scene_save` to write pending external edits, including an edit to a
subresource in a file that no open scene uses. Saving a different property
in the same file also writes those edits. If a transaction check rejects
that save, inspect the earlier pending value before retrying.

A saved single-resource Inspector edit from a clean global history moves
the global save point. Saving its undo or redo does the same when the
named file owns the action. The global stack is shared, so check the
latest action before choosing a file. A save of one resource cannot
certify earlier unsaved work in another. Mixed actions can still leave
global history dirty. Check `editor_history.global` and save remaining changes before switching
projects or upgrading.

Reverting or rolling back a file with an Inspector or atlas action in global
history clears the shared undo and redo stacks if clean. When global
history is dirty, RAH keeps the actions and invalidates the save point.
Save any edits you want to keep before reverting. After a revert or
replacement, use `resource_read` to find the current subresource addresses.
An address that no longer belongs to the file returns `not_found`. If the
next undo or redo targets a detached child, it returns `conflict` without
advancing the shared history. Save remaining work before starting a fresh
editor session to clear that history.

**`resource_create {path, class, properties={}, overwrite=false}`** constructs a concrete
native, extension or global script Resource, using the editor's property initialization,
and saves it through the editor resource save path. `path` must be a `.tres` or `.res`
in an existing project directory. Creation returns `path`, `uid` and the encoded resource
as `value`. Existing files give `conflict` unless `overwrite: true`. If the
file has pending resource edits, overwriting it returns `unsaved`. Save
those edits first. An overwrite or revert can return `conflict` if a loaded
property needs a different resource type. This includes the declared types
of dictionary keys and values. For example, remove a material's
texture reference before replacing the texture file with a Gradient.
When RAH repairs links in loaded arrays and dictionaries, each retains
its own read-only state. This flag applies in memory and does not
automatically persist across a reload.
When `resource_create` overwrites a texture in an open scene's read-only
array or dictionary, the property setter receives the repaired copy once.
If a property edit detached a shared container before the replacement,
`editor_undo` and `editor_redo` can reconnect it to the repaired copy.
This covers property actions with merging disabled, including RAH's
Inspector edits. Manual Inspector edits use merging and are excluded,
as are method arguments and direct UndoRedo calls.
Abstract, non-Resource and editor-hidden classes give
`bad_argument`. Property values accept the
forms above, and initial properties follow the same Inspector-visible rule. Nested `new`
values are limited to 16 resources deep, counting the outermost one. Creating or overwriting a file is undone with `transaction_revert`.

**`import_set_options {path, options, importer?}`** merges options with the Import dock's
current values and defaults, validates names and types against that importer's option
list, writes the `.import` metadata, and waits for reimport. `importer` is the internal
importer name, as returned by `resource_read` import metadata; omit it to retain the
current importer. Changing it performs the dock's resource cleanup without a confirmation
dialog. Add-on `EditorImportPlugin`s use the same path. Unknown options, unavailable
importers and incompatible option values give `bad_argument`, and so do options the
Import dock would hide or disable: read-only options, and options the importer's
visibility rule hides for the values being applied (an option revealed by another
option in the same call is accepted); failed import gives
`import_failed` and the write pipeline restores tracked files. The result includes
`path`, `importer` and the merged `options`. Transaction revert restores the saved metadata;
the editor can regenerate import-cache files, which are outside the file transaction.

**Path-valued properties and options stay in the project.** In all of these tools and in
`node_set_property`, a string (or array of strings) with a file, directory or save-file
hint must be empty or a `res://` or `uid://` path inside the project that does not pass
through a filesystem link; otherwise `bad_path`. Properties and options with a global
file or directory hint give `unsupported`. The stock Inspector accepts any typed path;
RAH refuses outside paths because add-on setters and importers act on them.

For an external resource's Inspector undo, supply the optional `resource` field to
`editor_undo` or `editor_redo`, alongside the existing required `scene` context. This
chooses the resource's history and saves that resource when `save` is true. Without
`resource`, these tools retain their scene behavior. `editor_history {scene}` exposes
external-resource actions in `global`; built-ins inside a scene use its scene history.

## Undo and revert

There are two kinds of undo. They are not the same.

| | Editor undo | Transaction revert |
|---|---|---|
| Tools | `editor_history`, `editor_undo`, `editor_redo` | `transaction_list`, `transaction_revert` |
| Works on | One scene's undo history in the editor | The bytes of files in the workspace |
| Scope | One action in one scene | Any files, one transaction or a range |
| Lasts | In memory only. A sandbox restart or a scene reload clears it. | The whole session, including restarts |

**Editor undo.** `editor_history {scene}` returns `{scene, actions, position, unsaved,
global, selection}`: the action names in that scene's history, the current position, the global
history, and the nodes selected in the editor (sorted scene-relative paths, empty unless that is
the scene being edited). `editor_undo` and `editor_redo` (`{scene, save=true}`) move one step. With `save`
on, the result is a file transaction like any other write. An empty history gives
`no_history`. Use this to step back through your own recent edits to one scene.

**Transaction revert.** `transaction_list {limit=50, offset=0}` returns `transactions`,
newest first, as `{id, tool, time, changed, reverts}`, with `total` and `truncated`.
`reverts` is a list of every reverted id (empty for other transactions). `transaction_revert` takes exactly one
of:

- `id`: undo that one transaction by restoring the files it changed to their bytes from
  before it.
- `to`: undo every transaction after `to`. `to: 0` restores the session's starting state.

It reloads the open scenes that the restored files affect and clears their editor undo
history. Other arguments:

- `cascade` (default false, `id` only). If a later transaction changed any of the same
  files or depends on a changed file, a plain `id` revert is refused with `conflict`, and `details.files` lists the
  files. With `cascade: true` those later transactions are reverted too, newest first.
  RAH records dependencies when it accepts a write, including a copy or rename to a
  registered binary extension. Deleting the copy later preserves the conflict.
  For saved GDScript, this includes literal paths in `extends`, `uses`,
  `preload()`, `load()` and `ResourceLoader.load_threaded_request()`, including
  dependencies reached through other files. This check of later writes
  excludes named classes and computed paths. Reverting a later write
  separately keeps its history.
  For older records, RAH follows the saved script versions from each write,
  even after later edits or deletions. Missing or corrupt saved data can
  prevent a revert. Historical script checks use recorded edges for changed
  native resources. These historical checks use the current UID registry.
  If a restored script, scene or native resource needs a file deleted or renamed later,
  the missing path also appears in `details.files`. A cascade undoes the
  whole deletion transaction, including any other changes in that write.
  A separately deleted sidecar can add another transaction. The check
  follows external references in saved text and
  binary resources and literal `extends`, `uses` and `preload()` references in
  scripts. It uses the proposed versions, preserves surviving replacements
  and ignores paths that were already missing. Runtime loads alone do not
  require restoring a deleted file.
  For named `extends` and `uses`, the restore check looks up the first
  name in each chain in saved `class_name` and `trait_name` declarations.
  It also checks explicit types in scripts that parse, including function
  signatures, collection arguments, casts and `is` tests. For example,
  `Array[Part.Inner]` depends on the script declaring `Part`.
  Explicit types can also refer to any top-level `struct_name` in a
  script, even if it has no `class_name`. A plain `struct` stays local.
  Direct member references count even without a type annotation.
  For example, `Part.new()`, `Part.Inner.new()`, `Part.create()` and
  `Part.Kind.IDLE` all depend on the declaration of `Part`. Only
  `Part.new()` can refer to a global struct in these examples. If the
  script also uses a static member of `Part`, it needs a class. A
  surviving global struct prevents restoring a class under the same
  name. Check the script with `script_validate` after such a replacement.
  A class can also be a value, as in `var factory: Script = Part` or
  `return Part`. The check follows direct values in assignments,
  parameter defaults, calls, collections, indices, casts, conditions,
  equality and membership tests, and `match` subjects, patterns and
  guards. This includes `Part is Script` and `Part["LIMIT"]`. A literal
  numeric index cannot select a script member. In `{Part = 1}`, the
  name is a label and creates no dependency.
  The check skips local bindings and enum keys used within their own
  enum. Each class's expressions are checked against its own bases,
  used traits and native members. Inner classes can also see constants
  and types inherited by an enclosing class. If one sibling inherits a
  constant called `Part`, another sibling can still need the global
  script `Part`. The check follows named and path-based inheritance,
  nested bases and direct literal aliases such as
  `const Lib = preload("base.gd")` with `extends Lib.Inner`.
  Chained aliases, traits on enclosing classes and unresolved
  bases can still lead to extra dependencies.
  The check does not infer the type of a receiver returned by a call
  or index.
  It prefers a surviving declaration, then the latest deletion, then
  the first deletion after the selected write. If both deletions name
  the same type in the same file but one declares a struct and the other
  a class, script versions present before the first deletion use the
  original kind. Later versions prefer the replacement. Ambiguous
  names, autoload aliases and names in strings or comments
  do not establish a dependency through this lookup.
  When a restored reference has no live UID target, RAH looks for a unique
  match in saved `.uid` and `.import` sidecars and native resource headers.
  This includes UID-only preloads. For a reused path, a cascade normally
  restores the last deleted version. If only the first deletion after the
  selected write carries the required UID, the cascade also undoes the
  intervening replacement. Surviving replacements keep their new identity.
  Missing or ambiguous UID records may leave references unresolved.
  The check does not verify replacement
  compatibility, embedded scripts, shader includes or computed paths.
- `discard` (default false). A revert that would overwrite pending edits in an open scene
  or a native external resource returns `unsaved`. This includes `.tres`, `.res` and
  registered binary extensions such as `.material` after a rename. Save the edits first or pass
  `discard: true` to replace them with the recorded bytes. Discard also reloads the
  saved owner of a pending attachment affected by a script or shader change.
  This clears pending overrides even when the file omits a default value
  or an unset shader parameter. The global undo history can still report
  unsaved work after a discard because other resources share it.

The result has `reverted`, the number of transactions undone. **A revert is itself a new
transaction**, so it can be reverted: `transaction_revert {id: <the revert's id>}` puts
the files back as they were before. A revert that changes no file records nothing. Reverts
restore recorded bytes even when they are noncanonical or fail invariants; the result
reports them as `{valid, files}` in `invariant_warnings`. Rollbacks report the same field in
error `details`.

Which to use: to take back your last edit to a scene, `editor_undo` is enough. To take
back a whole step, a file that is not a scene, a change from before a restart, or
everything, use `transaction_revert`.
File moves, renames, duplicates and deletes (`file_*`) have no editor undo at all; the dock records
none, so `transaction_revert` is the only undo for them.

## Node operations

Every node tool takes `scene`, opens it and makes it current before resolving nodes.
Paths such as `Group/Child` are relative to its root; `.` means the root. Absolute paths,
subnames, backslashes and `..` are `bad_argument`. `save` defaults to true, so the normal
write pipeline records file transactions, checks invariants and reports new warnings.
With `save: false`, use `scene_save` later.

- `node_add {scene, parent=".", type, name="", save=true}` accepts built-in Node types,
  script classes and registered add-on custom types that the Create dialog offers.
  It applies editor naming, owner, Control sizing and auto-created properties. Optional
  `name` belongs to the Create Node history action. Read the returned `node`, `name`,
  `type`, `script` and `created_properties`; sibling collisions may change the name.
- `node_instance {scene, parent=".", path, index=-1, save=true}` instances a scene. Use
  `paths: [...]` instead of `path` for several scenes in one action. Exactly one must
  be nonempty. All instances succeed or none do. A cycle is `conflict` with reason
  `cyclic`; loading or instantiating failure is `load_failed`. The result lists `nodes`
  and `paths`.
- `node_rename {scene, node, name, save=true}` updates NodePaths and, when the editor
  setting permits, animation tracks. Names must be nonempty, valid and have no edge
  whitespace. A leading `%` enables unique naming; a unique-name collision is
  `conflict` with reason `unique_name_taken`. Read `previous`, `node`, `name`, `unique`,
  `changed`, `animation_tracks` and `history` in the result.
- `node_reparent {scene, nodes: [...], new_parent, index=-1,
  keep_global_transform=true, save=true}` keeps the global transform by default.
  `index` refers to the destination's current non-internal children **before** moving;
  `-1` appends. A descendant destination or invalid index is `bad_argument`. Container
  layout gets one editor frame before saving. The result lists `previous`, `nodes`,
  `changed`, `renamed` and `animation_tracks`.
- `node_delete {scene, nodes: [...], delete_animation_tracks=true, save=true}` removes
  nodes and related tracks by default. False keeps related tracks and NodePaths as the
  editor's unchecked delete box does. The result lists `removed`, `tracks_removed` and
  `animation_tracks`. Root deletion is refused, including inherited roots.

- `node_duplicate {scene, nodes: [...], save=true}` duplicates nodes with signals, groups,
  scripts and instancing, inserted after the last selected sibling of each parent, with
  serial names (`Sprite2D2`). NodePaths and animation tracks that point at the original are
  not rewritten, as in the editor. The result lists `nodes` (sources) and `duplicates`.
  The root is `not_editable` (`root`); nodes the Scene dock does not list are `not_editable`
  (`non_editable_instance`, `internal`, `unowned`), because no click can select them. That includes
  a node your scene owns below a foreign node of a non-editable instance: the dock lists nothing
  below a node it does not list (`details.hidden_by` names the hiding node).
- `node_change_type {scene, nodes: [...], type, save=true}` replaces each node with a new
  node of `type`, keeping storage properties that differ from the old type's defaults,
  persistent connections (without deferred and one-shot flags), groups and children. The
  scene root may change type. The editor copies only properties that differ from a default
  instance of the old type, so a custom type's own, unchanged script stays behind (read `scripts`
  in the result). A script the editor would copy but the new type cannot extend is refused with
  `bad_argument` (`script_incompatible`); detach it first or pick a type it extends. Instanced
  scenes (`instance`), foreign and inherited nodes (`foreign`, `inherited`) are `not_editable`.
- `node_save_branch {scene, node, path, overwrite=false, reset_position=true,
  reset_rotation=false, reset_scale=false, save=true}` writes the branch to a new `.tscn`
  or `.scn` (the folder must exist) and replaces it with an instance, in one undo action.
  The new file is written at once; editor undo restores the branch but leaves the file
  (use `transaction_revert`). Existing files need `overwrite: true` (`conflict`, reason
  `exists`); a branch that contains the scene it would overwrite is `conflict` (`cyclic`);
  an open scene is `conflict` (`scene_open`). The root, instanced scenes, children of
  instances and inherited nodes are `not_editable` (`root`, `instance`, `foreign`,
  `inherited`). The result gives the new instance `node`, `file` and `uid`.
- `node_attach_script {scene, nodes: [...], script | new_script, inherits="", template="",
  save=true}` attaches an existing script, or creates `new_script` from a template as the
  Script Create dialog does, then attaches it with the editor's property carry-over. The
  new file name follows the project's script naming setting; read `script` in the result. A
  nonempty `template` is used even when the dialog's Use Template box is off (it switches the
  box on for that call, as clicking it would, without changing your setting); an empty one lets
  the dialog choose, which is the Empty template when Use Template is off.
  A script whose base does not fit a node is `bad_argument` (`incompatible_base`); an
  existing `new_script` file is `conflict` (`exists`); an unknown template is `bad_argument`
  (`template_not_found`, the message lists the choices). Built-in scripts (a `::` path) are
  `bad_path`. Attaching or detaching on several nodes clears the editor selection afterwards; a
  single node stays selected, as in the editor.
- `node_detach_script {scene, nodes: [...], save=true}` detaches scripts; custom-type nodes
  keep their base script, as the editor does. Nodes without a script are skipped; if none has
  one the call is `bad_argument` (`no_script`).

Lists must be nonempty and contain no duplicate nodes. Selecting an ancestor and its
child operates only on the ancestor. Scene-tree feature profiles are honoured. Unknown
types return `not_found` with up to five suggestions; abstract, virtual, unexposed,
non-Node or disabled types return `bad_argument`. Structural edits to foreign, inherited
or internal nodes return `not_editable` with `details.reason` (`foreign`, `inherited`,
`internal`); root deletion/reparent uses `root`, and a disabled Scene tree uses `profile`.
Adding children under inherited or instanced parents is allowed, as in the editor.

Add, instance, rename, reparent, delete, duplicate, change type, save branch and script attach
and detach use the scene history, including a rename that
only turns on the `%` unique name; the result's `history` says which history changed. A
no-op rename reports `history: "none"`.
`transaction_revert` restores exact saved bytes for either history and clears affected
scene histories. Editor undo follows the editor's serialization; it need not restore
original formatting byte for byte.

## File operations

`file_move`, `file_rename`, `file_duplicate` and `file_delete` are the FileSystem dock's commands
with explicit paths and no dialogs. They are write calls, so every file they touch (the files
themselves, `.import` and `.uid` sidecars, rewritten dependents, `project.godot`) belongs to one
transaction. **The dock records no editor undo** for any of them; `transaction_revert` is the undo, and
it restores every touched file to its exact bytes. Reverting a move of an open scene closes that scene's
tab (the file is gone); reopen it with `scene_open`.

- `file_move {paths: [...], to, overwrite=false, create_folder=false}` moves files and folders into the
  folder `to`, each keeping its name. An item inside another listed folder is dropped, as in the dock.
  `.uid` and `.import` sidecars move with their file and UIDs are kept. Scenes and resources that
  depend on the items are rewritten (ext_resource paths; the dock saves open dependent scenes first
  and reloads them), open scenes follow their file, and file-typed project settings and autoloads that
  named an item are updated and `project.godot` saved. `overwrite: true` replaces an existing *file*;
  folders are never replaced. `create_folder: true` creates `to` (the Move dialog's Create Folder).
- `file_rename {path, name}` renames a file or folder in place, with the same fix-ups. `name` is a
  name, not a path. Changing the extension needs one the editor recognizes.
- `file_duplicate {path, to}` copies a file or folder to the complete path `to` (missing folders are
  created; the target must not exist). Copies get new UIDs; an imported file gets its own `.import`;
  a copied folder's internal references point at the copy; nothing that referenced the original
  changes.
- `file_delete {paths: [...], force=false}` deletes files and folders **permanently** (the workspace is a
  copy and the transaction keeps the bytes; the dock would use the system trash). Sidecars and imported
  data go with the file, and a project setting that named it (for example the main scene or icon) is
  cleared. If other files depend on the items, or an autoload names one, the call is `conflict` with
  reason `dependents` and `details.dependents` lists up to 50; this is the Remove dialog's warning.
  `force: true` is its "Remove them anyway": the dependents stay and refer to nothing. They are not
  loaded, and the result lists them as `dependents_unchecked`. A scene that is open must be closed
  first (`conflict`, `open_scene`).

Results list what moved: `moved`/`from`/`to`/`type`/`uid`, `files` (every old to new file path, up to
500) and `scenes.renamed` (open scenes whose path changed). **Only resources are rewritten.** A path
written as a string in GDScript (`preload`, `load`, constants), a shader, `.cfg`, `.json` or `.txt` is
left alone and no longer finds the file (known issue E26). After a move or rename the result's
`unrewritten_references` lists such files with the old path and line (up to 100); fix them, then run
`script_validate`.

`unrewritten_references` is a **bounded literal search**, not a parser, and it says what it did not cover.
It reads `.gd`, `.gdshader`, `.gdshaderinc`, `.cfg`, `.json`, `.txt`, `.md`, `.csv`, `.tscn`, `.tres` and
`project.godot` files and finds the old path in two spellings: the complete `res://` path, and (in scripts
and text, not in scenes or resources) a quoted string that is not a `res://` path but names the file once
resolved against the folder of the file that holds it (`"../data/stats.tres"` in `res://scripts/a.gd`;
each hit then carries that `spelling`). It does not see paths built at run time, strings in other file
types or binary resources. Read `unrewritten_references_scan` before trusting an empty list:
`incomplete: true` means a limit or an unreadable file left something out. `skipped_files` names the
files over the size limit (1 MiB) or that could not be read (up to 50; `skipped_total` counts them),
`stopped` says which limit ended the scan early (`files`: 3000 files read, `references`: 100 hits,
`paths`: 300 moved files searched for), and `limits` states them. Check the skipped files yourself.

Refusals (`details.reason`): `root`, `protected` (`project.godot`, the bridge add-on),
`protected_descendant` (a folder that contains the bridge add-on, such as `res://addons`: moving, renaming
or deleting it would take the add-on along; `details.path` names it, and a sibling add-on or any file
inside `res://addons` other than the bridge can still be named directly; copying such a folder is
allowed), `sidecar` (name the file, not its `.uid` or `.import`), `sidecar_target` (a `.uid` or
`.import` name as the new name of a rename or the copy of a duplicate: the editor creates those with
their file), `bad_path`, `not_found`, `same_path`/`same_name` (nothing to do),
`case_only` (renames that change only the case), `exists` (a target that exists; `overwrite` replaces a
file only), `into_itself` (a folder into itself or its subfolder), `invalid_name`, `leading_dot`,
`empty_name`, `extension`, `duplicate`, `duplicate_target`, `target_folder`, `target_not_folder`,
`sidecar_exists`, `dependents`, `open_scene`. The dock itself refuses the root, the name rules
(`empty_name`, `invalid_name` for `/`, `\` and `:`, `leading_dot`, `extension`), an existing target
and a folder into itself; the rest are RAH's guards. A refusal changes nothing.

If the dock reports an error part way, the call returns `file_operation_failed` with the editor's
messages in `details.errors`, the items it had already moved in `details.files` and `details.scenes`, and
the transaction restores every touched file from a full byte comparison (a replaced file is found even
when its size and time stamp match the old one's). A move that fails still makes the dock save open
dependent scenes and `project.godot` (E27); RAH refuses the known cases first.

When a file operation fails or is rejected after it moved an open scene, the scene is not lost. A tab with
**unsaved edits** stays open with its edits and is listed in `stale_scenes` (its file was restored, so
the tab no longer matches it; `scene_save` writes the tab's state, `scene_close {discard: true}` drops
it); a clean tab is reloaded from the restored file. Either way the tab is back at the path it had. No
automatic recovery closes a scene that has unsaved edits; only `discard: true` does that.

## Imported 3D animation

Import a self-contained animated GLB with `asset_import` or
`asset_import_chunk`. Instance it in a scene and add a local
AnimationPlayer beside the model. Use `scene_read` to find the actual
node names. For a model named Model with a skeleton and player directly
beneath it, send these arguments to `skeleton_info_3d`, `animation_keys`,
`animation_library_import` and `animation_keys` in order. Replace Slide
with a clip from the source listing.

```json
{"scene":"res://motion.tscn","node":"Model/Skeleton3D"}
{"scene":"res://motion.tscn","player":"Model/AnimationPlayer"}
{"scene":"res://motion.tscn","source":"Model/AnimationPlayer","player":"Player","library":"moves"}
{"scene":"res://motion.tscn","player":"Player","animation":"moves/Slide"}
```

`skeleton_info_3d {scene, node}` opens the scene and reports `bone_count`
and `bones` in index order. Each entry has an index, name, parent index
(-1 for a root), local rest transform and current local pose. Reading
the skeleton does not advance playback or save the scene.

`animation_library_import {scene, source, player, library, save?}` copies
the source player's default library from inside an instance to a new
named library on a local player. Both paths are relative to the scene
root. The tool adjusts track paths to keep targeting the same nodes and
bones, leaving the source unchanged. It accepts uncompressed 3D position,
rotation and scale tracks. An unsupported track, missing target or bone,
or existing library name refuses the whole operation. The copy is one
scene undo action. It saves by default. Pass `save: false` for a preview.

The result lists the full names in `animations`. Play one with
`$Player.play("moves/Slide")` in game code or set the local player's
`autoplay` property. Avoid playing a second clip on the same bones from
the original player. Reimporting the model does not update the local
copy. Check the saved pose over time with game probes or GPU captures.

## Animation keys

`animation_keys` reads, and `animation_key_insert`, `animation_key_delete` and `animation_key_move` edit, the
keys of an AnimationPlayer's animation the way the Animation panel does. In sandbox mode they aim the panel at
the player and the animation first (as selecting the player and choosing the animation does), run the panel's
own command and record its undo action. In live mode they never aim or unpin the panel: the person must already
have that player and animation open in their Animation panel (otherwise `not_ready` / `animation_panel_untargeted`).
Read the track indexes and key times with `animation_keys`, then address keys by `track` and `time`.

Only animations **stored in the open scene** can be edited. An animation from an external library resource,
or from an instanced or inherited scene, is `not_editable` (`external_animation`): edit it where it is
stored. Imported (`read_only`) animations, compressed tracks (`compressed`), in sandbox mode a panel pinned
to another player (`pinned`; live mode refuses an untargeted panel first as `not_ready` /
`animation_panel_untargeted`) and a `reset: true` answer that would store the RESET animation outside the
scene, because the player's default library is an external resource or comes from another scene
(`external_reset`), are `not_editable` too. The player must be an AnimationPlayer the Scene dock lists
(`bad_argument`, `not_animation_player`; `not_editable` for an unlisted node). `animation` is the name with
its library prefix: `walk`, or `library/walk`.

- `animation_keys {scene, player, animation=""}` is read-only. Without `animation` it lists the player's
  animations (`name`, `length`, `tracks`, `in_scene`). With it, it lists the tracks (`index`, `type`, `path`,
  `interpolation`, `loop_wrap`, `update` for value tracks, `key_count`, `compressed`) and each track's `keys`
  (`time`, `transition`, encoded `value`; a Bezier key is `[value, in_x, in_y, out_x, out_y]`), from the live
  scene including unsaved edits. The scene must be open (`not_open` otherwise).
- `animation_key_insert {scene, player, animation, nodes: [...], property, time, reset?, bezier?,
  overwrite=false, save=true}` is the Inspector's key icon on a property of the listed nodes, in one
  "Animation Insert Key" action. The key holds the node's **current** value: set it first with
  `node_set_property` (a separate action, as in the editor). Every existing value or Bezier track for the
  property is keyed (a Bezier track also when its path is the property plus a component, `scale:x`); only
  when there is none a new value track is created, with linear interpolation, loop wrap on, and update mode
  *continuous* for numbers, vectors, colours and the other interpolable types and *discrete* for the rest
  (a RESET track for the same path donates its update mode and interpolation). `reset` and `bezier` are the
  answers to the confirmation the editor shows when a new track is needed: *Create RESET Track(s)* (default
  `default_create_reset_tracks`, on) and *Use Bezier Curves* (default `default_create_bezier_tracks`, off;
  Bezier tracks are made per component, `scale:x`, `scale:y`, and only for int, float, Vector2, Vector3,
  Quaternion, Plane and Color values). **With RESET on, the editor creates a `RESET` animation in the
  player's default library when there is none, and a RESET track with a key at time 0 for every resettable
  new path - also when you only key an existing track.** Pass `reset: false` to avoid it. Asking for what the
  dialog would not offer (`reset: true` in the RESET animation itself or for non-resettable keys, `bezier:
  true` for a string) is `bad_argument` (`reset_unavailable`, `bezier_unavailable`). `time` runs from 0 to the
  animation's length (`time_out_of_range`) and is stored at float precision, as the editor's cursor is; a
  time that is not finite as a float, such as `1e100`, is `bad_argument` (`not_finite`). A key exactly at
  that time on a track the call would key is `conflict` (`key_exists`; `details.keys` lists them) unless
  `overwrite: true`, which replaces the value and keeps the key's transition, as the editor does silently.
  A key that is only *approximately* at that time (within about 0.00001 s) is `conflict` (`inexact_overlap`)
  even with `overwrite`: the editor's undo would put the replaced key back at your time and lose its own
  (known issue E33). `details.keys` lists those keys, each with its `time` and the `requested` time. Use the
  key's own time (`animation_keys` lists it) or move the key first. `property` is a plain property the
  Inspector lists (`bad_argument`: `property`; `property_path` for `position:x`, `self_animation` for a
  player's own `current_animation`). The result lists `keys` (`track`,
  `path`, `type`, `time`, `created`, `replaced`), `tracks_created`, `reset` (`enabled`, `animation_created`,
  `tracks_added`) and `bezier`.
- `animation_key_delete {scene, player, animation, keys: [{track, time}], save=true}` is Delete Selection on
  those keys, in one "Animation Delete Keys" action. Tracks stay, even when they lose their last key. A track
  or key that does not exist is `not_found` (`track`, `key`); the same key twice is `bad_argument`.
- `animation_key_move {scene, player, animation, keys: [{track, time}], offset, overwrite=false, save=true}`
  moves the keys together by `offset` seconds, as dragging the selection does, in one "Animation Move Keys"
  action. A key may not move before time 0 (`time_out_of_range`), `offset` may not be zero (`zero_offset`)
  and the offset and every destination must be finite as a float (`not_finite`); moving past the animation's
  length is allowed, as in the editor. A moved key landing exactly on a key that is not itself moving
  replaces it (undo restores it): refused as `conflict` (`key_exists`, `details.keys`) unless `overwrite:
  true`. A moved key landing only approximately on such a key is refused as `conflict` (`inexact_overlap`)
  with or without `overwrite` (E33, as for insert; `details.keys` lists each such key with its `time` and
  the `requested` destination). A moved key landing on a key that moves too is fine. The result lists
  `moved` (`from`, `to`) and `replaced`.

The editor records these actions in the scene's history (`history: "scene"`), and `editor_undo` and
`editor_redo` undo them one call at a time (on Bezier tracks, stock Redot's undo restores values and handle
coordinates but resets non-free handle modes to `FREE`, known issue E34; use `transaction_revert` when exact
file bytes matter). Saving with `save=true` keeps any earlier unsaved edits of the
scene (the other write tools do the same): they are in the file the call saves, and the scene is clean
afterwards. Keying several nodes clears the editor's node selection afterwards
(a single node stays selected). Not covered (use the editor, or ask for a tool): the track
context menu's *Insert Key Here*, the 3D viewport's transform key (position/rotation/scale 3D tracks),
keying a sub-resource's property, the key inspector's *Time* field, the Bezier view, cut/copy/paste and
the other Edit menu commands, and AnimationTree.

## Sprite art and sprite sheets

Four tools do what the Sprite2D editor's menu does, and three what the SpriteFrames editor's sheet dialog and
animation controls do, without the dialogs. The commands run in the editor's own plugins and record the
editor's own undo actions in the scene's history (`history: "scene"`); nothing a person left in a dialog is read,
and nothing a call does is left for the next one.

**Sprite art.** `kind` is `collision_polygon` or `light_occluder` (a sibling node per traced island) or
`polygon_2d` or `mesh_2d` (the sprite is replaced). The tools trace the sprite's current frame: its region,
`hframes`, `vframes` and frame, flip, offset and centering count. `simplification` (0.01 to 10 on a 0.01
step, default 2), `shrink` (0 to 10 pixels, default 0) and `grow` (0 to 10 pixels, default 2) are the preview
dialog's settings; a value outside the range or off the step is `bad_argument` (`range`, `step`,
`not_finite`) where the dialog would clamp or round it. The alpha threshold (0.1) is fixed by the editor.

- `sprite_art_preview {scene, node, kind, simplification?, shrink?, grow?}` is read-only and needs the scene
  open (`not_open`). It returns `rect` (the traced frame in texture pixels: `[x, y, w, h]`), `polygons` (what a
  call would create, in the node's own coordinates, as lists of `[x, y]`) and `texture_polygons` (the same in
  texture pixels); for `mesh_2d`, `vertex_count`, `triangle_count` and `vertices`. `would_create` lists the
  nodes. `valid` is `false`, with `problem`, where the real call would be refused for having nothing to create
  (an empty image). Long lists are cut (`truncated: true`).
- `sprite_art_create_sibling {scene, node, kind, simplification?, shrink?, grow?, save=true}` adds one node per
  traced island after the sprite's siblings (children of the sprite when it is the scene root), owned by the
  scene and with the sprite's transform. **One undo step for the whole call**: the editor records one step
  per island (known issue E35), so a two-island sprite is two steps in the editor and one here
  (`stock_actions` says what the editor would have recorded, `actions` is 1). The result lists `created`
  (`path`, `type`, `points`), `parent` and `as_child`.
- `sprite_art_convert {scene, node, kind, simplification?, shrink?, grow?, save=true}` replaces the sprite with
  a Polygon2D (its polygons and UVs; the sprite's offset stays on the node) or a MeshInstance2D (offset and
  centering baked into the vertices), in place and with the node's name; matching properties carry over. Unlike
  the editor's Convert commands, which skip Change Type's checks (E36), it refuses an inherited node or one of
  another scene, and the root of an instanced scene (`not_editable`: `inherited`, `foreign`, `instance`). The
  scene root may be converted.

Refusals, for all three: a node that is not a Sprite2D (`bad_argument`, `not_sprite_2d`); one the Scene dock
does not list (`not_editable`: `internal`, `unowned`, `non_editable_instance`) or that belongs to an
instanced scene with editable children (`foreign`); no texture (`empty_texture`); a texture with no image to
trace, such as a placeholder, viewport or canvas texture (`image_unavailable`); a frame with no area or
art with nothing to trace (`bad_argument`, `invalid_geometry`, with the editor's text; for a mesh, fewer than
three vertices).

**SpriteFrames.** The node is an AnimatedSprite2D or AnimatedSprite3D (`bad_argument`, `not_animated_sprite`)
that the Scene dock lists, with SpriteFrames stored **in the open scene** (`not_editable`:
`no_sprite_frames`, `external_resource` for an external `.tres` or the frames of an instanced or inherited
scene, `read_only`). External frames would go to the global undo history and a scene save would not write them:
edit them where they are stored.

- `sprite_frames_info {scene, node, sheet?, h?, v?, frame_size?, separation?, offset?}` is read-only. It lists
  `animations` (`name`, `fps`, `loop`, `frame_count` and `frames`: `index`, `duration`, and `texture`, or `atlas`
  and `region` for an `AtlasTexture`), `animation` (the node's current animation), `in_scene` and `read_only`,
  from the live scene including unsaved edits. With `sheet`, `sheet` in the result holds `texture_size`, the
  Auto Slice estimate `estimated: {h, v}` (`null` with `estimated_reason: "image_unavailable"` for a texture
  that hands out no image: the editor's own Auto Slice would crash on it, known issue E37) and, with `h` and
  `v`, `regions` (`cell`, `region`) and `frame_size`.
- `sprite_frames_add_from_sheet {scene, node, animation, sheet, h, v, frame_size?, separation=[0,0],
  offset=[0,0], cells?, order="selection", save=true}` appends frames to an existing `animation`, as the Select
  Frames dialog's Add Frame(s) does: one `AtlasTexture` per cell (the sheet is an external resource of the
  scene), duration 1, in **one undo step**. The grid is `h` by `v` frames; `frame_size` `[w, h]` defaults to
  what the dialog computes in its frame-count mode, `(texture - offset - separation * (count - 1)) / count`
  with integer division, and the grid must lie inside the texture (`bad_argument`, `grid_out_of_bounds`; the
  dialog silently clamps its spin boxes). `cells` are cell indices `h * y + x` in the order they would be
  clicked, with no repeats (`cell_out_of_range`, `duplicate_cell`; an empty list is `no_cells`); leave it out
  for Select All. `order` is `selection` (the order of `cells`) or by row (`lr_tb`, `lr_bt`, `rl_tb`, `rl_bt`)
  or by column (`tb_lr`, `tb_rl`, `bt_lr`, `bt_rl`), which sorts the chosen cells as the dialog's Frame Order
  does. The sheet is a `res://` file that exists (`bad_path`, `not_found`) and loads as a texture
  (`bad_argument`, `not_texture`). The animation is named in the call: **the panel's selected animation and the
  node's current animation are not changed** (in the editor you must pick the animation in the list first, which
  records Change Animation and plays it). The result lists `added` (`index`, `cell`, `region`), the frame
  counts and `frame_size`.
- `sprite_frames_animation_add {scene, node, name, save=true}` adds an empty animation with that name in one
  step (the editor's Add Animation button makes `new_animation` and needs a rename). As in the editor, the new
  animation becomes the node's current animation (`node_animation` in the result). A name with `/` or `,`, or an
  empty one, is `bad_argument` (`bad_name`; the editor would silently change it); an existing name is
  `conflict` (`animation_exists`).
- `sprite_frames_animation_set {scene, node, animation, fps? | loop?, save=true}` sets the speed (0 to 120 on a
  0.01 step: `range`, `step`) or the loop flag, one per call and one undo step each (the editor's speed field
  merges a drag into one step). A value equal to the current one is `bad_argument` (`no_change`). The result
  has `before` and `after`.

As for the other write tools, `save=true` keeps earlier unsaved edits of the scene in the file the call saves.
Not covered (use the editor, or ask for a tool): external SpriteFrames files, creating or assigning
SpriteFrames, adding frames from files or the clipboard, moving, deleting or retiming frames, duplicating,
renaming or removing animations, autoplay, the preview dialog's alpha threshold, region dragging and the 3D art
tools.

## TileSets and tile brushes

Two read tools, six TileSet writes and two brush writes do what the TileSet editor's atlas commands and the
TileMapLayer editor's tile and terrain brushes do, without the panels. The commands run in the editor's own plugins
and record the editor's own undo actions; nothing a person left in a panel (the selected tiles, the tool, the toolbar)
is read, and nothing a call does is left for the next one. The TileSet must exist already: creating TileSets, terrain
sets, physics or custom data layers, patterns, scene collections, per-tile data, atlas merging, moving or resizing
tiles, the picker and the map selection (select, move, cut, copy, paste) are not covered.

**Targets.** A TileSet is a `.tres` or `.res` file (`path`) or a TileSet built into a scene (`path` is the scene and
`sub_resource` the id after `::` in its path, as for `resource_set_property`). A write on a built-in TileSet opens the
scene and makes it current. A brush names a scene and a `TileMapLayer` node (`scene`, `node`) the Scene dock lists
(layers in editable instances are allowed). The deprecated `TileMap` node, and the internal layers of one, are
`unsupported` (`deprecated_tile_map`); a layer that is disabled, hidden or without a TileSet is `not_editable`
(`layer_disabled`, `layer_hidden`, `no_tile_set`), as the editor shows no painting panel for it. Imported files
and TileSets built into another scene are `not_editable` (`read_only`).

**History.** The result says where the call recorded its undo action (`history`). A `.tres` TileSet records in
the **global** history and a TileSet built into a scene in the scene's, for every atlas call including
`tileset_atlas_set_property` (the editor's own inspector would record a built-in TileSet's field in the global history;
RAH records it where the TileSet is stored, so an unsaved edit marks its scene: `scene_close` refuses it without
`discard`). `editor_undo` and `editor_redo` reach the global history of a `.tres` with `resource` set to the file, and a
built-in TileSet's history with the scene. Brushes always record in the scene's history.

After a discard or reload, a global action can still refer to a detached
atlas source or a removed resource file. If that action is next, undo or redo returns `conflict`
without advancing history. Selecting another resource still uses the same
stack. Save any remaining edits before reopening the project in a fresh
editor session to start with empty history.

For a TileSet file, a saved atlas command from a clean global history
moves the save point, as does a saved undo or redo of that command
through the same file. This covers sources stored inside the TileSet
file. An unsaved undo blocks snapshots, upgrades and project switching
until the saved state is restored or the changes are saved. Use
`editor_history.global` to check for other pending edits. If you change
the region size without saving and then remove out-of-bounds tiles,
save the scene to mark the combined edits saved.

**Busy and refused strokes.** A call made while a drag of the TileMapLayer editors or the atlas source editor is open
is `busy`, before it changes anything (no scene is opened, no node selected, no TileSet shown). A stroke whose computed
cells would pass the cell limit or leave -32768..32767 (a brush stamps several cells from a point; a terrain solver can
fix neighbors) is refused with nothing changed (`too_many_cells`, `cell_out_of_range`). A `seed` gives the stroke its
own random generator and leaves the editor's global random sequence alone.

- `tileset_info {path, sub_resource?, source?, limit=200, offset=0}` is read-only. It lists the tile size, shape,
  layout and offset axis; `sources` (`id`, `type` `atlas`, `scenes` or `unknown`, `name`, and for an atlas `texture`,
  `margins`, `separation`, `texture_region_size`, `use_texture_padding`, `grid_size`, `tile_count` and
  `tiles_outside_texture`); `patterns` (`index`, `size`, `cells`); and `terrain_sets` (`mode`, `terrains` with
  `name` and `color`). With `source`, the source's `tiles` are paged (`atlas_coords`, `size_in_atlas`,
  `alternatives`, `animation_frames`, `terrain_set`, `terrain`, `probability`). `read_only` is whether the editor
  would refuse to edit it, `history` where an edit would record, `open` whether its scene is open. It reads the live
  state, including unsaved edits, and works on a scene in a tab that is not the active one.
- `tilemap_cells {scene, node, rect?, limit=1000, offset=0}` is read-only: the layer's `tile_set` (file and
  `sub_resource`, `in_scene` and `read_only` as the scene the call names sees it: a TileSet built into an instanced
  scene is `read_only` here, and is edited by naming that scene and its `sub_resource`), `used_rect`, `enabled`, `visible` and its used cells in row order (`cell`, `source`,
  `atlas_coords`, `alternative`), paged (limit at most 5000). `rect` is `[x, y, w, h]`. It works on a scene in an
  inactive tab and never switches tabs or records history.
- `tileset_atlas_add {path, sub_resource?, texture, save=true}` adds an atlas source from a `res://` texture, as Add Atlas
  Source does: its region size is the TileSet's tile size, with no margins or separation. The editor then asks whether to
  create tiles in the non-transparent regions; the answer here is No (`tileset_tiles_auto`). It returns `source`,
  `grid_size`, `texture_region_size`, `action` and `history`. The new source has no path until the file or scene
  is saved, and the editor would record commands on it in another history, so later commands on it are refused
  (`not_editable`, `unsaved_source`) until it is saved: leave `save` true.
- `tileset_atlas_set_property {path, sub_resource?, source, property, value, save=true}` sets `name`, `margins`, `separation`,
  `texture_region_size` (both at least 1) or `use_texture_padding`, as the atlas inspector does (`[x, y]` for the sizes,
  at most 65536). A value equal to the current one is `bad_argument` (`no_change`). The result has `value`,
  `grid_size` and `tiles_outside_texture`: a tile the new grid leaves outside the texture stays in the source until
  `tileset_tiles_auto` removes it, and a saved file cannot load it again. A `margins`, `separation` or
  `texture_region_size` value that would leave tiles outside the texture is therefore refused when `save` is true
  (`conflict`, `tiles_outside_texture`, nothing changed); make the edit with `save: false`, remove the tiles with
  `tileset_tiles_auto` (`remove_outside`, `save: true`), which saves a TileSet that reloads. Undo of a field acts on the
  source it was set on (the editor's own inspector would set it on whichever source the panel shows then, known issue
  E39), in the history of the file or scene the TileSet is stored in.
- `tileset_tiles_auto {path, sub_resource?, source, mode, save=true}` runs an Advanced menu command: `create_opaque` makes a tile in each
  grid cell with an opaque pixel (alpha above 0.1), `remove_transparent` removes tiles whose region is fully transparent,
  `remove_outside` removes tiles outside the texture. The grid may have at most 65536 cells and the texture 16,777,216
  pixels. It lists `created` or `removed` (at most 256 coordinates, with the count). A command with nothing to do is
  `conflict` (`nothing_created`, `nothing_removed`, `no_tiles_outside`).
- `tileset_tiles_create {path, sub_resource?, source, tiles: [{atlas_coords, size=[1,1]}], save=true}` creates 1 to 4096 tiles as the
  Setup tool's drag does (action "Create tiles"), or one tile larger than 1 x 1 ("Create a tile", the Shift-drag). Every
  tile of a call has the same size and lies inside the grid; a tile that overlaps an existing one or another is
  `conflict` (`occupied`) where the editor's drag silently skips occupied cells.
- `tileset_tiles_remove {path, sub_resource?, source, tiles: [{atlas_coords, alternative=0}], save=true}` removes tiles and
  alternatives as the Select tool's Delete does, in one undo step that restores their properties. An alternative of 0
  is the tile; above 0, that alternative only. They must exist (`not_found`), and an alternative is a stored id: one
  with a flip or transpose bit (4096, 4097, ...) is `bad_argument` (`transformed_alternative`).
- `tileset_alternative_create {path, sub_resource?, source, atlas_coords, save=true}` creates the tile's next alternative and returns
  its id. Undo removes it but leaves the tile's next alternative id (known issue E38).
- `tilemap_paint {scene, node, tool, points, tiles? | pattern? | erase?, transform?, random?, scattering?, seed?,
  contiguous?, save=true}` paints with the Tiles editor. `tool` is `paint` (a stroke through `points`, joined by lines as
  mouse motion is; 1 to 4096 points), `line` or `rect` (exactly 2 points) or `bucket` (1 point; `contiguous` is for the
  bucket). A point is a cell inside -32768..32767; for `paint` and `line`, it is where the brush's top-left cell
  lands. The brush is exactly one of `tiles` (the palette selection, 1 to 256 `{source, atlas_coords, alternative}`
  with ids 0 to 32767: several tiles make a pattern as the palette does; an atlas tile's alternative is a stored id,
  never a transformed one (`transformed_alternative`: use `transform`); a scene collection tile uses `[0, 0]` and its
  scene id as the alternative), a TileSet `pattern` index, or `erase: true`. `transform` (at most 8 of `rotate_left`,
  `rotate_right`, `flip_h`, `flip_v`) is applied as the buttons do and refused where they are disabled
  (`bad_argument`, `transform_unavailable`: scene tiles cannot be transformed, a pattern on a non-square grid cannot
  be rotated). `random` is Place Random Tile (with `scattering` 0 to 1000 in steps of 0.001 and an optional `seed`); they do
  not apply to the eraser. A stroke may write at most 65536 cells, the cells a stamped brush covers included, and all
  of them inside -32768..32767 (`too_many_cells`, `cell_out_of_range`, checked before anything is recorded; a
  bucket fill from an empty cell is bounded by the layer's used rectangle, which the editor also fills only inside, and
  from a tile by the used cells). The result lists `touched`, `changed`, the bounding `rect` and up to 256
  `cells` with `before` and `after` (`null` is empty), and the layer's `used_rect`. A stroke that records no action
  (a bucket fill from an empty cell outside the used rectangle) is `conflict` (`nothing_painted`). One undo step
  ("Paint tiles").
- `tilemap_paint_terrain {scene, node, tool, points, terrain_set, terrain?, mode="connect", tile?, erase=false,
  contiguous=true (bucket only), seed?, save=true}` paints with the Terrains editor. `mode` is `connect`, `path` or `pattern`
  (which needs `tile`: a tile of that set whose terrain pattern is painted); in rect and bucket strokes the editor treats
  path as connect. `terrain` is required unless `erase`. The editor solves the neighbors, so more cells than the points
  may change. A stroke may write at most 4096 cells, the neighbors the solver fixes included, and none outside
  -32768..32767. A terrain no tile uses is `not_editable` (`no_terrain_tiles`).
  The result is the same as `tilemap_paint`'s ("Paint terrain").

A scene save after an erase or an undo settles the layers that hold erased cells first (the editor drops erased cells on its
next update), so no file keeps a cell with no tile, and runs no other layer's update. As for the other write tools,
`save=true` keeps earlier unsaved edits of the scene or file in what it saves. The editor used to crash while it
exited after a TileSet with patterns was shown (known issue E42, avoided: the pattern previews are made on the main thread).

## Playtesting

Use `game_run` to play a saved scene in data mode. It runs the real game headlessly with
Dummy audio. `scene` defaults to the project's main scene, `duration` to 5 seconds, `fps`
to the project's `physics/common/physics_ticks_per_second` and `timeout` to duration
plus 30 seconds. Duration is at most 600 seconds and timeout at most 900. Explicit `fps`
accepts 1..1000; omitting it always keeps the positive project physics rate, even above
Redot's setting hint. Unsaved scene edits are refused unless `save: true`; that
save uses the normal transaction pipeline. The project must use the standard SceneTree
main loop; custom main loops return `unsupported`. During playtesting the bootstrap
tree reports `get_tree().get_class() == "RAHGameTree"`; `is_class("SceneTree")` remains
true. This lets the agent hold physics until configuration is ready. The `RAHRegistry`
class exists in the game process, but its singleton is not created. Make the
launcher's `--call-timeout` longer than the run's timeout plus cleanup time.

For example, hold an action until the game reports a result:

```json
{
  "duration": 5,
  "timeline": [{"t": 0, "action": "move_right"}],
  "probes": [{"path": "Player:position:x", "every": 0.25},
             {"path": "GameState.result"}],
  "until": {"path": "GameState.result", "op": "!=", "value": ""}
}
```

Timeline entries are ordered by `t` in seconds. Choose one input kind: `action`, `key`
(a key name such as `A`), `mouse_button` with `position: [x, y]`, or `joy_button` with
optional `device` (default zero). `pressed` defaults to true and action `strength` to 1.
Holding continues until an entry with `pressed: false`. Times round to physics frames;
a t=0 event applies before the first step and frame N applies before step N+1.
Duration rounds up to a whole physics frame. Valid timeline frames are 0 through
`frames - 1`; timestamps rounding outside the run return `bad_argument` naming the
entry. For example, at 60 physics Hz and duration 1.01, `t: 1.009` rounds to frame 61
and is refused; `t: 1` rounds to the last valid frame 60 and is accepted.

`fps` controls `--fixed-fps` only. The project physics rate is never reset. Timeline
times, probe times, frame counts and seconds use the project rate, returned as
`physics_fps`. Duration frames are `ceil(duration * physics_fps)`. The bounded render
iteration cap starts at `max(2, ceil(frames * fps / physics_fps) + 2)`.
Add one iteration per capture in the longest screenshot schedule, or 128
iterations for interactive play, to get the final `--quit-after` limit.

Probe paths are relative to the scene root (`Player:position:x`), absolute under the
running root (`/root/Main/Player:position:x`), or autoload fields (`GameState.result`).
Use `every` seconds or `at: [seconds]`, not both. Omitting both samples only at the end;
every probe includes the final frame on orderly termination, including `until` and an
agent-acknowledged stop. Forced termination can only return samples already received.
Values use the read tools' encoding. Before input begins, the running game checks every path, signal and action.
A typo returns `bad_argument` naming it.

`until` accepts a path comparison (`==`, `!=`, `<`, `<=`, `>` or `>=`), a signal such as
`{"signal": "Player:died"}`, or `{"scene_changed": true}`. It is checked after physics
steps. The result contains `run_id`, `scene`, `fps`, `physics_fps`, `frames`, `seconds`, probe rows
`{t, frame, values}`, `until_value`, errors with their resource file, line, stack and frame,
warnings, capped output lines, exit code and debugger mark cursors. `ended_by` is
`duration`, `until`, `stopped`, `timeout`, `crash` or `exited`. Check errors even when a run
reaches its duration: script errors are recorded without pausing, and breakpoints are
skipped. A game that quits itself preserves its exit code. `truncated` or
`encoder_truncated` means part of the result exceeded a budget.

### Audio capture and silence checks

Add `"audio": {}` to `game_run` to record the final game mix in data or
GPU mode. The Dummy driver writes stereo 16-bit PCM at the project mix
rate. Capture follows physics time, so paused time adds no samples. It
uses neither the microphone nor the desktop audio device. Games that
skip playback in headless mode need GPU mode to exercise that sound.

To check a cue, give the game an input that triggers it and allow for the
game's response and audio buffer latency. For example, in a game with a
short sound on `ui_accept`:

```json
{
  "duration": 2,
  "timeline": [{"t": 0.5, "action": "ui_accept"}],
  "audio": {"checks": [
    {"from": 0, "to": 0.4, "expect": "silence"},
    {"from": 0.5, "to": 1.5, "expect": "sound"}
  ]}
}
```

The final `audio` result includes `path`, `sha256`, `sample_rate`, `channels`,
`sample_frames`, `seconds`, linear `peak` and `rms` levels and `silent`.
A peak below -60 dBFS across both channels counts as silence. An empty
recording has a null silence verdict. Optional `checks` accept 1 to 16
intervals in seconds, including the start and excluding the end. Each
interval must span at least one sample frame. Inspect `audio.passed`
and each check's `peak` and `status` (`passed`, `mismatch` or `incomplete`).
An early end fails unfinished checks. A sound check detects signal,
not the identity or perceived quality of a cue. Check game errors too.

When a sandbox run ends during a sound, the final probe can still show
the player as playing. After the scene closes, the mixer releases stopped
streams without adding a physics step or appending samples to the WAV.
Use `log_limit_bytes` to check the process log for shutdown diagnostics
and check that the result is untruncated.

On orderly completion, collect `audio.wav` alongside any PNGs using
`artifact_collect` with the run ID. A crash or forced stop can leave
no finalized recording. Keep the WAV within 256 MiB per player and the
mix rate at or below 192 kHz. For a group, set `audio` on the shared plan
or on individual players. A player's audio options replace shared options.
Official template runs do not support capture.

### Interactive playtests

Use `game_run` for each request. Start one editor game and reuse its
`run_id` until it finishes. The game pauses before physics frame one. A
pause holds the game loop, including idle processing. It does not freeze
wall clocks, external services or threads started by game code.

1. Start with `{"interactive":"start","probes":[{"path":"Player:position:x"}]}`.
   Replace the example path with a property in your game. Omit probes to
   start without watching any properties. The usual scene, save, fps, until
   and screenshot options apply. For GPU stepping, request `"screenshots":{"at":[]}`
   at startup if the launcher allows mode switching.
2. Use `{"interactive":"inspect","run_id":"<id>","paths":["Player:position:x"]}`
   to sample up to 128 properties at a frame boundary. Omit paths to read
   the startup probes. Inspection does not change the play state.
3. Advance a paused game with the following request. Input times are relative
   to the beginning of this step. Held buttons, actions and fingers persist
   across steps. Validate a press and release in one step or send them in
   separate steps. Registered game calls use the same timeline format.

```json
{"interactive":"step","run_id":"<id>","frames":12,"timeline":[
  {"t":0,"action":"move_right"},
  {"t":0.1,"action":"move_right","pressed":false}
]}
```

4. Use `{"interactive":"resume","run_id":"<id>"}` to run in real time.
   Use `{"interactive":"pause","run_id":"<id>"}` to pause again. Inspect
   `host_info.game_instances` for the active run ID, process, state and
   frame count. Use `game_stop {}` to end the game early.

Steps default to one physics frame and cannot exceed `remaining_frames`.
A step rejects invalid input before advancing. Set `capture:true` on a GPU
step to capture its last frame. Collect screenshots after the run. A session
allows 10,000 timeline entries and 128 screenshots in total. Each live reply
reports `state`, `frames`, `values`, diagnostics and any calls made in that
step. A terminal reply includes the ordinary run result and `state:"finished"`.
Inspect the most recently finished session by ID to fetch that result.
If a startup probe disappears between samples, live checkpoints list it in
`missing_probes` and still report the completed operation. Do not resend
the inputs. Explicit inspection of a missing path returns `bad_argument`.
If a watched property disappears during sampling, the finished result has
`ended_by:"invalid"` and an `error` explaining which path failed.

Interactive sessions default to 60 simulation seconds and a 300-second
wall timeout, including pauses. Set `duration` and `timeout` at startup to
change them. Send timelines only on steps. Groups, networking and official
template runs use ordinary playtests. Interactive games use a single window
for embedded input. Stop before editing, switching projects or switching
render modes. An active session also defers local upgrades.

### Mouse coordinates

Each mouse or touch event in a `game_run` timeline can set `position_space`.
Set it on both press and release, including in per-player plans.

- `window` (default) uses raw game window pixels. Existing timelines keep
  their original behavior. A headless window can be much smaller than the
  displayed game.
- `viewport` uses logical pixels in the root viewport, before any camera
  or node-local conversion. Use it for fixed-layout UI targets.
- `normalized` uses fractions of the visible root viewport. Each component
  must be in 0..1. The origin is the top left. A value of 1 is the far edge,
  which may lie outside a control's hit area. Aim inside the target.

RAH reads the current viewport and transform at each event, including stretch
and letterboxing. For example, click the center of the playable area in either
data or GPU mode with this timeline.

```json
{"timeline":[
  {"t":0.2,"mouse_button":1,"position_space":"normalized","position":[0.5,0.5]},
  {"t":0.3,"mouse_button":1,"position_space":"normalized","position":[0.5,0.5],"pressed":false}
]}
```

### Hover, drag, scroll and touch

Set `position` and optionally `position_space` on each event. Use exactly
one event kind per entry in a shared or per-player timeline.

- `mouse_motion: true` moves the simulated pointer and updates hover. To
  drag, press a mouse button, send one or more motions, then release the
  button. The motion carries the held button mask and the delta from the
  previous mouse event. The first motion without an earlier position has
  zero delta. Supply intermediate positions for a path. For a native
  drag-and-drop, move onto the destination before releasing there. In GPU
  mode RAH completes a drop on the hovered root control at the injected
  position before sending the release. Hover-time drop previews and nested
  viewports may still use the physical cursor.
- `scroll: "up"`, `"down"`, `"left"` or `"right"` sends a wheel press and
  release together. Optional `factor` is positive, up to 1e7, default 1.
  Controls may treat each event as a single step regardless of factor.
- `touch: 0` puts finger 0 down. Move it with `touch_drag: 0`, then lift
  it with `touch: 0, pressed: false`. Indices 0 through 31 are independent.
  A second press on an active finger, or a drag or release without a press,
  fails before launch. Only touch and button events take `pressed` among
  pointer events. Redot's project settings for emulating mouse from touch
  and touch from mouse still apply.

For example, hover over a slider, drag right and scroll down at the endpoint.

```json
{"timeline":[
  {"t":0.1,"mouse_motion":true,"position_space":"normalized","position":[0.25,0.5]},
  {"t":0.2,"mouse_button":1,"position_space":"normalized","position":[0.25,0.5]},
  {"t":0.4,"mouse_motion":true,"position_space":"normalized","position":[0.75,0.5]},
  {"t":0.5,"mouse_button":1,"pressed":false,"position_space":"normalized","position":[0.75,0.5]},
  {"t":0.6,"scroll":"down","position_space":"normalized","position":[0.75,0.5]}
]}
```

These events go through Redot's input system without moving the desktop
cursor. For hover, data-mode games with motion, scroll or touch events use
`--single-window` just like GPU games. Read event positions in scripts.
Polling the OS cursor in a GPU game can still return the physical position.
`game_run_template` continues to accept only action timelines.

### Multiple instances (Windows)

Add `instances` to `game_run` to launch two to four independent processes in
one call. Names must be unique, case-sensitive ASCII identifiers of 1 to 32
characters. For example:

```json
{"instances":["host","client_1"],"duration":10,"timeout":30}
```

All members share a saved scene, frame rate, maximum duration and stop conditions.
By default they also share a timeline, probes and screenshot schedule. The project can read its label with
`OS.get_environment("RAH_INSTANCE")`. Labels do not set up networking.
Processes advance independently. Each gets a fresh full copy of the saved
workspace (including imports), its own working directory, user data and
temporary folder, and a Windows job that contains its descendants. Allow disk
space for one copy per instance. Copies are removed after exit. As with a
single run, only use trusted projects. Code can access external files.

The call stays pending until all members finish. Its `instances` array follows
request order. Check each member's `instance`, `pid`, `run_id`, `ended_by`,
`exit_code`, logs, diagnostics and probes. A rejected game plan has
`ended_by: "invalid"` and an `error` on that member. A failure to prepare
or launch the initial processes aborts the call and cleans up started members.

Clients that support concurrent requests can read `host_info.game_instances`
while the group is pending (names, process and run IDs, frames and state).
`game_stop {"instance":"client_1"}` targets one member. An unknown name is
refused. `game_stop {}` stops the whole group. The reply lists the members
actually stopped. Omit `instances` for the original single-game result and
session storage. Interactive sessions remain single-game. See also [exported multiplayer tests](#exported-multiplayer-tests-windows).

In GPU mode each player renders its own hidden window. A screenshot
request at either level requires GPU mode and can trigger a launcher
mode switch. For example, capture both views at one second, then take
one more image of the client. The observer renders without saving images.

```json
{
  "instances": ["host", "client", "observer"],
  "network": {"host": "host"},
  "duration": 3,
  "screenshots": {"at": [1]},
  "plans": [
    {"instance": "client", "screenshots": {"at": [1, 2]}},
    {"instance": "observer", "screenshots": {"at": []}}
  ]
}
```

Each player can request up to 128 captures. Read each result's `screenshots`
and call `artifact_collect` with that player's `run_id` as `artifact_id` and
a distinct delivery name. Captures survive cleanup of the private copies.
Compare the reported physics frames and probes. Equal frame numbers do
not guarantee that network messages have arrived at the same time.

Use `plans` to give named players different inputs, game tool calls or
probes. This works with both offline and networked groups. For example, in
a project with movement actions and a Player node, have one player move
right, another move left, and a third stay still.

```json
{
  "instances": ["alice", "bob", "watcher"],
  "duration": 1,
  "timeline": [{"t": 0, "action": "move_right"}],
  "probes": [{"path": "Player:position:x", "every": 0.1}],
  "plans": [
    {"instance": "watcher", "timeline": [], "probes": []},
    {"instance": "bob", "timeline": [{"t": 0, "action": "move_left"}]}
  ]
}
```

Each entry names a member once and supplies one or more of `duration`, `timeline`,
`probes`, `screenshots` and `audio`. An omitted field inherits the shared schedule. A supplied array
replaces it in full, including an empty array to clear it. Here Bob inherits
Alice's probe schedule. The watcher produces no probes. Read `calls` and
`probes` on each result in `instances` order. Times use the project physics
rate and the usual limits apply to each player. Invalid plan syntax is
rejected before saving or launching. Game-specific checks such as action
and node lookup run in the selected game. If one fails, a networked group
stops before simulation. Independent offline peers can still finish.

For independent offline replays, set the group duration to the longest run.
Give shorter members their own positive duration in seconds. For example,
`{"duration":10,"instances":["start","finish"],"plans":[{"instance":"start","duration":2}]}`
runs two fresh games together for two and ten seconds respectively. Inherited
inputs and probes must fit the shorter run too. Group only independent cases
that can use separate project and user data copies. Networked groups and
exported players require a shared duration.

To connect the group, add `network` and name one member as the host.
The editor paces connected simulations at the physics rate even when
the plan has no replication checks. Group startup copies the workspace
for each member. Linked workspaces and scans over 100,000 entries are refused.
The launcher reserves a private player folder per editor. After an editor
crash it drains the job and removes that folder, leaving captures and session
transactions intact. Killing the launcher itself or holding files open can
still leave copies on disk. Check the session before cleaning it.

```json
{"instances":["guest","server"],"network":{"host":"server","timeout":10},"duration":5}
```

This requires the network capability. RAH binds an ENet server to an
OS-assigned port on IPv4 loopback and then launches the clients. The default
multiplayer peer is installed before scene entry. Use the normal multiplayer
API and leave that peer in place. The editor waits for all members to agree
on peer IDs and validate their plans before releasing the first physics
frame. Connection callbacks can run during startup. After release the games
advance independently, without frame synchronization. At the scheduled end
of a run, each player waits up to two seconds for the others to finish their
last frame before closing its connection. Early stops still take effect
independently.

Check `network.status` for `ready` or `failed`, and `network.port` for the
selected port when available. Each member reports its `role` and, once
connected, its `peer_id` and sorted list of remote `peers` at startup.
The host has ID 1. The setup timeout defaults to 10 wall seconds (0.001 to
60, capped by the run timeout). On failure inspect `network.reason` and
`network.instance` when present. A stop during setup cancels the group,
even if it names one member. Waiting clients have a null PID and finish
as `not_started` if the host fails before launch. After startup, targeted
stops work as usual.

#### Checking replicated state

Use `network.checks` to verify a change on every member. For example, in
a game where one client can claim a point and the host shares the score,
send the action only to the client. Leave the host and observer idle.

```json
{
  "instances": ["server", "player", "observer"],
  "network": {
    "host": "server",
    "checks": [{"path": ".:score", "expected": 1, "by": 1.5}]
  },
  "duration": 2,
  "plans": [{"instance": "player", "timeline": [{"t": 0.2, "action": "claim"}]}]
}
```

Check `network.replication.passed` and `failed_instances` separately from
`network.status`, which describes startup. A pass requires every game to
finish by duration or its stop condition with exit code zero, no runtime
or game-call errors and all checks passed. A missing or unsupported property
makes that game plan invalid. An interrupted or incomplete run cannot pass.

Supply 1 to 16 unique probe paths (up to 512 characters each). Values must
be booleans, strings up to 256 characters, or finite numbers of magnitude
at most 9007199254740991. Comparisons are exact. Use a discrete game value
such as a score or sequence number. Each member samples the path before
simulation and after each physics step, independently of its probe schedule.
The optional `by` is in simulation seconds, rounded to the nearest physics
frame from frame 1 through duration. It defaults to the final planned frame.

Each member's `replication` array reports the path, expected, initial and
actual values, deadline (`by_frame`) and first frame of the final continuous
match (`settled_frame`, null without a qualifying change). A check passes
only if it starts different and settles by the deadline. Look for
`already_matched`, `mismatch` or `late` when it fails. Checked runs pace
physics at roughly real time to allow packet delivery. Peers still have
independent clocks. This checks observed state, so use distinct inputs
and a control run without the action to rule out independent local changes.

#### Disconnecting and rejoining clients

Use `network.reconnects` to take a named client offline and reconnect it to
the original loopback host in the same game process. Physics, input timelines
and probes continue during the outage. The host and other clients stay live.
For example, disconnect an observer while a player claims a point in a game
that sends the current score to newly connected clients.

```json
{
  "instances": ["server", "player", "observer"],
  "duration": 2,
  "network": {
    "host": "server",
    "reconnects": [
      {"instance": "observer", "disconnect": 0.2, "reconnect": 1, "by": 1.5}
    ],
    "checks": [{"path": ".:score", "expected": 1, "by": 1.8}]
  },
  "plans": [{"instance": "player", "timeline": [{"t": 0.6, "action": "claim"}]}]
}
```

Specify 1 to 8 client outages in order. Times are simulation seconds
rounded to physics frames. The disconnect must be after frame zero.
The reconnect must be later and before the deadline, which defaults to
duration. Start the next outage strictly after the preceding deadline.
Runs with outages use real-time pacing even without replication checks.
Leave time for peer notifications. Each peer has its own clock.

Check `network.recovery.passed` and `network.recovery.events`. Each event
reports the old and new peer IDs, scheduled frames, and the frames when
each game saw the departure and the full new roster in `left_frames` and
`joined_frames`. Possible statuses are `passed`, `not_disconnected`,
`not_reconnected`, `incomplete` and `late`. An interrupted run, runtime
error or truncated membership history prevents a group pass. The per-game
`membership` history holds up to 128 changes sampled before physics steps.
The original `peer_id` and `peers` describe startup. During a run,
`host_info.game_instances` shows the latest connection state and peer ID.

RAH closes and reopens the managed ENet client. Guard RPCs and peer ID
lookups while disconnected. The game must handle the new ID, reassign
authority as needed and restore missed state. Check `network.replication`
separately to verify restored values. A successful rejoin alone cannot
establish that a game restored its state. Host migration and restarting
a stopped process are outside this operation.

Only one run or group can be active. While its call is pending, only `ping`, `host_info`,
`debug_read`, `game_stop`, `log_read`, `transaction_list`, `handoff_status`,
`job_status`, `job_list`, `job_cancel` and `job_result` are
answered. Every other call waits, including read-only tools and another `game_run`.
Direct registry calls outside the allow-list return `busy`. `game_run` also returns
`busy` while a write job holds the write lock, since game code can write files.

`game_stop {}` first sends `rah:stop` to the agent. If it already finished, it resends
its final message: the natural outcome stands and `stopped` is false. Otherwise it
finishes as `stopped`, includes a final probe sample and returns `stopped: true`.
The tool forces termination only if no final message arrives within two seconds.
Both stop and run replies wait for process cleanup, at most ten seconds after cleanup
begins; `cleanup_failed` means RAH could not confirm the run processes ended; they may still be running until the session ends. `containment_unverified` means the same when no game process handle was available.
Windows runs get a separate job object immediately after launch. An exit before job
assignment keeps its natural result and exit code. Failed assignment warns `containment`
and falls back to finding and terminating descendants by parent process id. Timeout
forces termination; descendants remaining after natural exit are cleaned too. The
launcher job remains the session backstop. A helper started in the first instant before
job assignment may outlive the run until the session ends. On other platforms only the
direct game child is supervised; per-run process groups are not implemented. Probe
traffic, game output and errors also reach `debug_read`, between
`debug_marks.start` and `debug_marks.end`. Runs do not change project files unless an
explicit save was requested; project code can still write files as in an ordinary game.
### Release-parity runs

A playtest runs on the editor binary, so RAH's classes exist in it. To check what a
player gets, export the project and run the official template instead.

`project_export {preset, path?, debug?}` exports a preset from `export_presets.cfg` in
process, with no dialogs, into a new folder under the sandbox's state folder, outside the
workspace. Every call makes its own folder (an unpredictable name, created fresh). `path` is
a relative file name inside that folder (no `..`, drive letters or backslashes:
`path_escape`); the default is the preset name plus the platform's extension. The result
lists `template` (`source` is `official` or `custom`: a preset that sets
`custom_template/debug` or `custom_template/release` exports with that template, as the
editor does), `output_dir`, `files` (`name`, `path`, `size`, `sha256`), and the export's
`errors` and `warnings`. It refuses, before creating anything, with `unknown_preset`
(listing the presets), `unsaved` (save first), `signing_required` (the preset signs with an
explicit identity, or is a signed Android release, but names no usable signing data; the
sandbox has no signing material, and automatic Windows certificate selection needs no
option data), `templates_missing` (`details.folder` names `export_templates/<version>` in
the sandbox's user data, where the official templates are read from; install them with
`tools/rah_templates.py`), `unconfigured`, `unsafe_dependency_target` (a GDExtension
dependency target in the project is absolute or would be written outside the export folder;
the details name the extension and target) or `containment` (the sandbox's state folder is
inside the workspace or its path holds a link or junction). A started export that fails is
`export_failed`; one that leaves a link in its folder is `containment`.

When loading saved files for `scene_read`, `resource_read`, `config_warnings`
or export, RAH keeps scene-local resources such as viewport textures from
resolving paths against the active editor tab. Tabs stay open. Exports still
refuse unsaved scenes. A file read alone cannot validate viewport paths.
Use `config_warnings` and check the log during instantiation, or run the scene.

Check `editor_errors` and `editor_warnings` on the export result alongside the
platform's `errors` and `warnings`. They cover engine messages during export.
If `editor_diagnostics_truncated` is true, check `log_read` for more context.

For long test traces in `game_run`, set `log_limit_bytes` to a total UTF-8 budget
from 1 to 3145728. This reads complete lines from the start of a private
game log after exit, bypassing debugger throttling. The byte count includes the
engine banner. Check `log_bytes` and `truncated`. A killed process may lose
buffered output.
The default clips at 16384 characters per record. Both modes cap at 2000 records
and report `truncated` when data is lost.

`game_run_template {preset?, duration?, timeout?, fps?, debug?, user_args?, timeline?, probes?, instances?, plans?, network?}` exports the
same way, then runs the official template with `--main-pack`, `--headless`, dummy audio,
`--fixed-fps`, a `--quit-after` limit, isolated user data and a wall-clock timeout. A preset
that sets a custom template is refused with `custom_template_refused`, so what runs is
always the official template. On Windows the game runs only inside a kill-on-close job; if
that cannot be set up the game is not started (`containment_unavailable`). Every `RAH_`
variable is removed from its environment. An ordinary launch uses the project's entry point.
Nonempty `timeline` or `probes` runs a temporary SceneTree script outside the pack.
It loads the main scene and sends action events on physics frames. For example,
use `timeline: [{"t":0.1,"action":"ui_accept"},{"t":0.2,"action":"ui_accept","pressed":false}]`
and `probes: [{"path":"Menu:visible","at":[0.05]}]`. Times are seconds from
scene startup. Frame zero shows the ready scene and autoloads before the
first physics or idle update. Frame N shows N completed physics ticks,
including deferred calls, physics timers, tweens and queued node removals,
before the next idle update. As in `game_run`, an action at frame N follows that sample and
precedes the next `physics_frame` signal. Render FPS can change how many
idle updates occur between samples. Compare runs at matching rates.
Use scalar properties (including components such as `Player:position:x`).
Use `at` for exact samples, `every` for intervals, or omit both for the
final frame. For an explicit `at` list the template samples only those
times. The sandbox also samples every property on an orderly final frame.
A missing property or action fails the scripted run. An early game exit leaves `scripted_complete`
false even if the exit code is zero. Check completion, `exit_code`, `probes`
and `export.editor_errors`. After scene teardown, the script waits up to one
second for the Dummy mixer to release stopped streams. This counts toward
the wall timeout and adds no gameplay frames. A mixer that fails to
advance within that second raises a warning. Ordinary startup has no
test script or mixer wait. Test it separately. The launcher
passes `user_args` after `--`. The result has `export`, `exit_code`, `seconds`, the capped `log`,
`log_bytes` (the log file's size), `errors` and `warnings` parsed from the log, and
`ended_by`: `duration` (exit code 0), `exited` (another code from the game), `stopped`
(`game_stop` ended it), `timeout` or `crash`. A log larger than about 2.5 MiB is read as
its first and last thousand lines only (`truncated` is true, and diagnostics from the
skipped middle are lost). Compare exit code and logged outcome with a data-mode `game_run` of the same scene.
The exported game has no RAH classes, so `ClassDB.class_exists("RAHGame")` is false there.
Asking for a `movie` returns `movie_unsupported_headless`: Movie Maker crashes in the
headless dummy renderer and writes no frames; use `game_run` screenshots in GPU mode. A
pending template run answers the same control calls as `game_run` and queues the rest.

### Exported multiplayer tests (Windows)

Use `game_run_template` with two to four unique `instances` to test one
official Windows export in separate processes. Each player gets a private
profile, temporary folder, driver, log and process job. They share the
executable, pack, working directory and `user_args`. Write saves to `user://`.
The driver loads the exported main scene. Test ordinary startup separately.

For a game where a client action requests a point from the host, try

```json
{
  "instances": ["guest", "host"],
  "duration": 2,
  "network": {
    "host": "host",
    "checks": [{"path": ".:score", "expected": 1, "by": 1.5}]
  },
  "plans": [{"instance": "guest", "timeline": [{"t": 0.2, "action": "move_right"}]}],
  "probes": [{"path": ".:score", "at": [0, 2]}]
}
```

Use the same names, action timelines, scalar probes and replication checks as
`game_run`. A player's plan replaces only the fields it specifies. Omit
`network` for independent offline processes. With `network`, the driver
installs a loopback ENet peer before loading the main scene. Leave that
peer in place. Connection setup uses the network capability and waits up to
`network.timeout` seconds (default 10, subject to the run timeout). Players
wait for membership before starting their timelines, then advance at
approximately real time on independent clocks. Use generous deadlines.
Reconnect schedules, screenshots and audio capture are editor-only.

Check `passed`, the shared `export` diagnostics and each row of `instances`
in request order. A clean group requires complete driver output, zero exits,
no player errors or warnings, matching membership when networked and all
requested checks passing. Inspect `network.status` for startup and
`network.replication.failed_instances` for failed checks. Include a control
run without the action to rule out unrelated local changes. Use `game_stop`
without an instance to stop the whole template group.

## Debugger capture

`debug_mark {label}` inserts a `rah:mark` record and returns `seq`. It changes only the
session-local debugger ring. `debug_read {since=0, session=-1, messages=[], limit=200}`
returns `records` (`seq`, `msec`, `session`, `msg`, `data`), `next` and `truncated`.
The cursor is inclusive; `next` is past examined records, including records skipped by
filters. Keep separate cursors per filter. `session: -1` means all sessions, and an
empty `messages` list means all message names. Limits are 1..2000.

The ring retains at most 5000 records and 64 MiB of raw payload. `truncated` reports
lost records or an encoding budget limit. Profiler and server-stat messages are dropped
unless `RAH_DEBUG_CAPTURE_ALL=1`. Captured messages come from each debugger's `debug_data`
signal before the editor consumes them; `rah:started` and `rah:stopped` include the remote
process id. Game runs add `rah:*` configuration, frame, probe and diagnostic messages.
`debug_request` is not implemented. A restart clears the ring.

## Known issues

Call `known_issues` before you diagnose anything odd: a crash, a refused operation, an
unexpected result. The defect may already be known and have a workaround.

- With no arguments it lists every issue.
- `id` returns one issue. An unknown id is `not_found`.
- `search` matches a word in the title, symptom or workaround.

Each issue has an `id`, `title`, `area`, `status`, `symptom`, `workaround`, `affects` and
`upstream`. The status is one of:

| Status | Meaning |
|---|---|
| `patched_in_rah` | The sandbox build carries a fix. |
| `worked_around` | RAH avoids the problem in its own tools. |
| `avoided` | RAH does not use the code that has the defect. |
| `open` | Not handled yet. Read the workaround. |

Check the issue status and workaround against this build. A source audit finding may still
need reproduction. Use tools/list to confirm that a suggested operation is available.

## Crash and restart

The launcher watches the sandbox. If the sandbox exits, or its socket closes:

1. The launcher answers every request that was waiting with a `-32603` error:
   "the sandbox stopped during this call and was restarted; the workspace is unchanged
   since the last completed call". File changes made during the interrupted call may
   remain; recovery records them in an `interrupted` transaction.
2. It starts a new sandbox on the same workspace, with a new process id and a new
   `sandbox-<n>.log`.
3. It sends the new sandbox the `initialize` request your client already sent, and the
   `initialized` notification. Your client does not need to initialise again.
4. It sends a `notifications/message` log notification at level `warning` that says the
   sandbox was restarted and that unsaved in-editor state was lost while files in the
   workspace were kept. The transaction store is kept too: `transaction_list` still shows
   earlier transactions and `transaction_revert` still works.
5. The new sandbox takes time to load. `tools/list` and `tools/call` wait until the editor
   is ready, up to 600 seconds, then fail with `-32603`.

What you should do:

- Call `host_info` and wait for `ready: true`. Expect a new `pid`.
- Assume anything that was only in editor memory is gone: unsaved edits (`save: false`)
  and editor undo history. Call `scene_list_open` to see which scenes are open. Files in
  the workspace stay.
- Check the last file you changed before you repeat the call.
- If it crashes again on the same call, stop. Report the call, the arguments and the tail
  of the newest `sandbox-<n>.log`.

The launcher gives up if the sandbox stops more than 3 times in 10 minutes. It then exits,
and the client sees the server end.

When your client closes its input, the launcher asks the sandbox to quit, waits up to 30
seconds, then ends it. The sandbox is also ended if the launcher dies.

## Notifications

- `notifications/tools/list_changed`: sent when the set of tools changes (for example
  after an add-on registers tools). Call `tools/list` again.
- `notifications/message` from the launcher, logger `rah`: sandbox restarts.
- A tool result can carry `notices: [{kind: "manifest_missing", addon, message,
  tool: "addons_manifest_draft"}]` once per enabled add-on per session. Expect this
  when a plugin without a manifest is first enabled; use the draft tool to inspect
  candidates before saving an overlay.
- Generated results can carry `recommendations: [{kind: "verified_adapter", addon,
  tool, reason}]`, at most once per tool per session. Pass the recommendation and its
  reason on to the person. Explain that a verified adapter records the add-on's real
  button/menu behavior on sample inputs, compares files, undo and diagnostics, and
  rechecks recordings after updates. It offers tested button equivalence on those
  inputs; the workflow is under Add-on tools, "Verified adapters". Do not claim a
  manifest provides it. An entry with `action: "rerecord"` (and `op`, `sample`,
  `differences`) means a verified adapter's own tool gave a result that differs from
  its recording; the adapter is now disabled.
- Results can also carry adapter notices, once each: `adapter_reverify` (an add-on
  changed and an op is being verified again), `adapter_mismatch` (an op failed
  verification and its tool is disabled) and `adapter_hung` (a call of an adapter tool
  did not finish before the sandbox restarted). A private supervisor check
  forwards notices it consumes in `notifications/message` under `params.data.notices`.
  Both fields also appear in `_meta` as `rah/notices` and `rah/recommendations`,
  including failed results; failure text includes them too.

## Add-on tools

Enabled project add-ons may provide `rah_tools.cfg` next to `plugin.cfg`.
`addons_list` includes `manifest: "shipped"|"overlay"|"missing"`,
`overlay: "active"|"shadowed"|"missing"`, `stale_version`, `stale`, `unpinned`,
`warnings`, `unscanned`, `scan_limited` and `rejected`, alongside the existing group fields.
A shipped manifest wins over an overlay and reports it as shadowed.

For an add-on without a manifest, call `addons_manifest_draft {addon, limit?, offset?}`
(default limit 100, maximum 500). It returns the format, porting/refusal/drift rules
and a method inventory from global script classes and the add-on's loaded extensions.
A manifest **calls the method, not the add-on's button**: the button may also validate,
record undo or refresh UI. An untested overlay does not establish button equivalence.
Prefer the add-on's method documentation and conservative capability declarations.
`addons_manifest_save {addon, text}` validates through the discovery parser and writes
accepted entries to `res://rah/addons/<id>/rah_tools.cfg` in a write transaction.
It reports rejected entries with reasons, writes nothing when none are valid, and
refuses an add-on that already ships its own manifest. Handoff carries the overlay.

**Add-on API 1 is frozen.** Editor and game tool descriptors and `rah_tools.cfg`
default to integer 1 when `api` is absent. Other versions are refused. In
`adapter.cfg`, `[rah] api = 1` is required. Each saved recording requires
`rah_api: 1`. Future RAH releases must keep reading these formats. An engine
upgrade can still change a target method or control. Reverify the recording
and inspect any mismatch before recording again.

Saving a manifest writes `plugin_version` from `plugin.cfg` and per-entry `pin`
hashes covering class/method, static/instance, argument names/types/defaults,
return type and any description override. A version change reports `stale_version`
for an overlay and revalidates/rescans entries. A changed pin refuses that entry
as `stale`; explicitly save it again after review. Authors can use
`addons_manifest_pin {addon}` to update valid entries in the active manifest (shipped first, otherwise the overlay) in the
workspace, through a transaction. Existing entries without pins remain usable and
are listed as `unpinned`. Pins are recommended, not required. Its
`[rah] id` names the group; `[tool.<key>]` generates `<id>_<key>` from `class`,
`method`, `object`, optional `annotations`, `requires`, and `description`. Enable the
group with `addons_enable` to generate its tools. `addons_list.generated` reports
their names. The editor checks the manifest for changes twice per second, including
removed entries, while preserving manually registered tools and group visibility.

An empty `object` calls a static method; `singleton:<Name>` calls an engine
singleton; `resource:res://...` calls a resource in the sandbox.
`plugin:<id>` calls that add-on's editor plugin instance; `autoload:<Name>` calls
its `@tool` autoload in the editor. They expose only add-on-declared script methods
or own methods of its loaded extension class;
inherited EditorPlugin, Node and Object APIs (including call/set, tree mutation,
lifecycle and editor integration) are refused, as is any method whose name starts with
`_`. A missing instance returns `not_found`.
These two targets may omit `class`; otherwise
use their global script class or their script's native base class. Other script-class
lookups require a global class, and resource scripts need to support execution in the editor
(for GDScript, `@tool`). Argument names, types and optional defaults come from the
method metadata. Descriptions use the override or the method's script/editor docs.
Object arguments use `res://` resource addresses or `{scene, node}` addresses;
other native values use the M1 `{type, text}` form where needed. Results have
`{value: ...}` encoded with M1. RID arguments/returns and invalid entries are
refused with an entry-specific warning. Write annotations use the ordinary
transaction pipeline, and all calls use the registry's visibility, denial and logs.

Generated singleton targets are limited to `ProjectSettings`, `Engine`, `ClassDB`,
`InputMap`, `TranslationServer`, `ResourceUID` and `Time`. Only methods declared by
that singleton's own class are eligible; inherited `Object` methods such as `call`
are refused. `ProjectSettings.save_custom` is refused because its path can name an
outside write destination. `load_resource_pack` is refused because it mounts an
arbitrary external archive. `globalize_path` and `localize_path` are allowed: they
convert strings without reading or writing files. `ProjectSettings.save` writes
only the project's configuration. `ResourceUID.create_id_for_path` is refused
because it reads arbitrary file contents to compute a hash. `ClassDB.class_call_static`
is refused because it could dispatch unreviewed native static methods. The other
eligible singleton methods act on engine/project state or convert/query values;
none writes to a caller-supplied destination. The native/extension static class
allow-list is empty, so `FileAccess`, `DirAccess` and `OS` static methods are refused.

Global script classes and project-script resource targets remain trusted project
code, with the same editor rights as registered handlers. Their author declares
`requires`; RAH validates it exactly as for `register_tool`, rejects unknown values
for that entry, and enforces declared denial at call time. Declarations do not
sandbox arbitrary project code. Resource and Object addresses still use the project
path/dependency checks. Undeclared methods cannot be called through a generated tool.

The advisory GDScript rescan reads external files and available built-in Script source.
It runs on manifest load/version change and follows lexical
calls into add-on helpers. It looks for FileAccess, DirAccess, OS process/shell APIs,
network classes, ResourceSaver, ProjectSettings.save and writes to `user://`.
Contradictions with `requires` or `readOnlyHint` appear in `warnings` and the log;
compiled methods are `unscanned`. A scan cut short by its bounds (1024 scripts, 1 MiB per
file, 8 MiB in total, 128 methods) lists the entry in `scan_limited`; that is incomplete
evidence, not a warning. The scan is bounded and cannot resolve arbitrary
dynamic dispatch, aliases, computed paths or all side effects. It grants no rights.
Recommendations cover invariant rollback, errors during the call, detected read-only
writes, undeclared isolated user/temp file changes or observable child processes,
rescan warnings and stale pins. Observations are call-window evidence, not proof of
attribution; filesystem/process sampling misses short-lived and out-of-scope effects.

Add-ons can optionally find `RAHRegistry` with `Engine.has_singleton` and register
handlers without depending on RAH in stock Redot. For a script under
`res://addons/<folder>/`, the registry uses `[rah] id` in `rah_tools.cfg`, or the
folder name when the file or key is absent. Registered tool names must begin with
that id and an underscore. A descriptor's `addon_id`, when present on a script
handler, must match. Compiled handlers without scripts must declare `addon_id`
matching a currently enabled project add-on's manifest id or folder name. This
identity declaration does not authenticate ownership; add-ons share editor rights.
Unregister tools on plugin exit.

Add-on groups start hidden. Call `addons_list {}` to discover groups; its result is
an array of `{id, tools, enabled, generated}`, wrapped as `{value: [...]}` in MCP
structured content. `host_info.addons` lists the same groups. Enable selected groups
with `addons_enable {"addons": ["rah_demo"]}` before calling their tools. The tools
then appear in `tools/list`. `addons_disable {"addons": ["rah_demo"]}` hides them
again. Both transitions send `notifications/tools/list_changed`; core tools always
remain visible. Calls to hidden tools return a `not_enabled` tool error naming
`addons_enable`. Group state resets to hidden on sandbox restart. `generated` lists
the manifest-generated tools.

The launcher accepts `--deny` with a comma-separated list of capabilities. A call
declaring a denied capability is refused, and `host_info` reports the denied set.
This is a declaration-based policy, not a security boundary for project code.

A `long_running: true` tool acknowledges with `{job: "job-..."}` before its
handler runs. Poll `job_status {job}` for `running`, `done`, `failed` or
`cancelled`, progress (0..1), message, and Unix-second timestamps (`finished` is
null while running). `job_list {}` lists these records (MCP wraps the array in
`value`). `job_result {job}` returns the finished handler result or tool error
with its captured log; it returns `busy` before completion. These four core job
tools are always listed. All four also work during pending `game_run`, including forced cancellation of read jobs.
A declared `output_schema` validates the completed handler result; the long-running
tool advertises the job acknowledgement schema to MCP callers.

Handlers can accept `(args, ctx)`, use `ctx.report_progress(fraction, message)`,
and await across frames. `job_cancel {job}` sets `ctx.is_cancelled()`; the state
stays `running` until the handler returns, then becomes `cancelled`. Cancellation
does not interrupt code or automatically undo successful writes. A write job
holds the write lock and one normal transaction from handler start to finish;
`game_run` and other writes return `busy`, reads remain available, and accepted changes appear
in `transaction_list` and can be reverted with `transaction_revert`. Failed writes
use the normal rollback pipeline. Read jobs do not hold the write lock.

`job_cancel {job, force: true}` requests a forced abort as `cancelled` (the
default `force` is false), settling after the current synchronous segment returns.
Its open write transaction rolls back
through the normal error path. For a verified suspended GDScript signal-await chain,
RAH disconnects every incoming wake connection (including awaited function states),
clears the abandoned stacks and releases the reservation. A continuation that has
already advanced to an unobservable later await, a native coroutine or an unrecognised
awaitable is quarantined instead: `job_status` exposes `quarantine` with its job id
and reason, and other writes and `game_run` return `busy` naming that job and reason.
RAH holds only its ObjectID after rollback. Completion or destruction releases the
quarantine; any resumed writes are recorded as external changes before the next job
transaction. A sandbox restart clears a stuck quarantine as a last resort.
Self-unregistration or force-cancel on a synchronous handler segment settles after
that segment returns. Finished jobs are unchanged.

Every job records its add-on owner. `unregister_tools(id)`, owner destruction and
sandbox shutdown abort unfinished jobs as `failed` with `owner_unregistered`, roll
back open transactions and sever continuations or quarantine reservations as above. Plugins should unregister on exit;
the editor also checks for freed handler objects each frame. Disabling a group
leaves running jobs alone, and status/result controls remain available. Immediately
before deferred dispatch, registration, group enablement and capability denial are
rechecked; revoked jobs fail with `not_found`, `not_enabled` or `denied` without
running. Explicit unregistration instead aborts them with `owner_unregistered`.

Logs are captured over each job's execution window, including across awaits;
overlapping jobs can include the same engine diagnostics. These are **window, not
attributed** diagnostics, marked `rah/log_scope: "window, not attributed"` in MCP.
The 500-entry budget may fill with unrelated events. Long-running handlers must
return a Dictionary (or `make_error`). Null fails with "job handler returned no
result" regardless of logs; logs never turn a Dictionary result into a failure.
Synchronous tools retain their existing null-after-error rule.
A coroutine on a tool without `long_running` returns `unsupported`. Job ids and
results are session-local: after sandbox restart, old ids return `not_found`.

Synchronous handlers also accept `(args, ctx)` or the older `(args)` signature.
The context supplies `get_tool_name()`, `get_undo_redo()` and `log(message)` in
addition to progress and cancellation. Return a Dictionary or
`registry.make_error(message, details)`. Use the undo manager when the matching
editor button records undo. Capability names are `network`, `external_process`,
`external_side_effects`, `person`, `gpu`, `restart`, `secrets` and
`dependency:<nonempty name>`; unknown names are refused at registration.

For running-game state, an autoload or game script registers a one-argument
synchronous handler through `Engine.get_singleton("RAHGameRegistry").call(
"register_game_tool", descriptor, handler)`, guarded with
`Engine.has_singleton("RAHGameRegistry")`. The singleton exists only during
`--rah-game` playtests, before autoload `_ready`. Guarded scripts still run in
stock 26.3 and exports. Game descriptors use the editor's strict schema and field
validation. Scripts under `res://addons/<folder>/` use the manifest/folder id and
enforce its prefix; other project scripts and compiled handlers may omit
`addon_id`, enforcing its prefix if supplied. Editor plugin enablement is not
required. There are no editor groups, transactions, generated tools, jobs or
context arguments in the game; `long_running: true` is refused. Denied declared
capabilities still apply. Return a Dictionary or the game registry's `make_error`.

Add timeline calls with the exact shape
`{t: 0, call: "rah_demo_score_add", args: {amount: 3}}`. The game checks all names
and arguments after autoload and scene `_ready`, before any timeline frame.
Unknown tools return `bad_argument` naming the tool and stop the game cleanly.
Input events and calls execute in timeline order on their rounded physics frame.
Results list `game_tools` and `calls: [{t, frame, tool, result | error}]`; frame zero
is the first physics step. Each error has a message and optional code/diagnostics.
Handler failures, invalid returns and null-after-error become error rows while
later events continue. Engine diagnostics also remain in the run's errors/warnings.
Received call rows survive early exits and forced stops.


Folder ids without a declared manifest id are lowercased, replacing each character
outside `[a-z0-9_]` with `_`: `zylann.voxel` uses `zylann_voxel` and
`res://rah/addons/zylann_voxel/rah_tools.cfg`. Colliding ids are refused. Native resource
manifest targets allow only public instance methods declared by this add-on's loaded
extension class; inherited Resource/Object APIs, foreign classes and statics remain
refused. Compiled methods are unscanned; review their source and requires flags.

### Verified adapters

A manifest tool calls the add-on's method. A **verified adapter** goes further: RAH
presses the add-on's actual button on sample inputs, records what happened, and checks
the tool against that recording, again after every add-on update. Manifests stay the
default. Make an adapter when the person asks for that certainty, or agrees to it after
you passed on a `verified_adapter` recommendation. It takes longer: every recording and
verification starts a scratch editor.

**Where it runs.** Recording and verification run in the launcher's **replay sandbox**: a
second, scratch editor on a mirror of your workspace, with its own empty user data. Your
editor's open scenes, undo history and settings are never touched, and nothing the
replay writes reaches your workspace. If the launcher has no replay sandbox the tools
answer `replay_unavailable`. The four tools are sandbox tools (data and GPU mode); live
mode refuses them.

**The workflow** is draft, record, save, verify.

1. **Draft.** `addons_adapter_draft {addon, limit?, offset?}` (limit 1-500, default
   100) returns `roots` (the top controls the add-on put into the editor, and the Tools
   menu), a page of `controls` each with a `locator` and fingerprint, `total` and
   `truncated`, `refused` controls, `bindable_tools` (the add-on's generated tools),
   `step_keys`, an example `format` and `example_steps`, the `layout` and `rules`, and
   the current `adapter` state if one exists. Page until `truncated` is false. Use the
   locators exactly as returned. A control that is not the add-on's own cannot be driven
   (`not_addon_control`; `ambiguous_owner` when two add-ons claim it).
2. **Record.** `addons_adapter_record` needs `addon`, `op` (the operation key,
   `[a-z0-9_]`), `steps` (1 to 64) and `samples` (1 to 16). It is a job: it answers
   `{job}`; poll `job_status` and read `job_result`.
   - A **step** is `{action, target, ...}`. `action` is `press` (a button), `menu` (a
     menu or Tools menu item, with `item`), `set` (a field, with `value` and optional
     `submit`), `select` (an option, list or tree entry, by `index` or `text`, with
     optional `column`) or `wait` (`frames`, or `until: "idle"`; no `target`). `target`
     is a locator `{root, path, class, text?}`. `timeout_frames` and `timeout_s` bound
     one step. `action` and `target` are the step's keys (`target` is required for every
     action but `wait`); a step never uses `kind` or `control`, unknown step keys are
     refused, a `wait` step takes no `target` (and `until` can only be `"idle"`), and a
     `set` step requires `value`.
   - A **sample** is `{name, args?, fixtures?}`. `args` are the input values of that
     sample. A fixture `{path, text}` or `{path, base64}` is a `res://` file written
     before the run. Every sample starts from the same reset state.
   - **Inputs.** `inputs` maps each input name to a JSON schema, and `arg_kinds` says
     what it is (`res_path`, `scene_path`, `node_address` or `plain`). A string that is
     exactly `@arg:<name>` in a step value, a dialog handler, `editor_state` or
     `method_args` becomes that input. There is no interpolation (`"res://@arg:x"` is
     refused) and locators take no token.
   - **Editor state.** `editor_state` sets what a person would have set by hand:
     `scenes` to open, the `current` scene, the `selection`, `edit` (a node or
     resource in the inspector), `main_screen` and `files` selected in the FileSystem
     dock.
   - **Dialogs.** `dialogs` lists handlers, `{class, title?, text_contains?, owner?,
     max?, button?, path?, fields?}`: which dialog to expect and how to answer it
     (`button` is `ok`, `cancel` or a button's text; `path` answers a file dialog). A
     dialog no handler matches is **closed, never confirmed**, and the sample fails with
     `unknown_dialog` (its class, title, text and buttons are in the details, so you can
     add a handler). An OS-native file dialog is `native_dialog` and cannot be recorded.
   - **Method comparison.** `binding` names the generated tool (`<addon>_<key>`) that
     calls the same add-on method, and `method_args` gives its arguments. RAH then runs
     both on every sample and compares them.
   - Also: `description`, `route_policy` (`auto` or `button`), `mode` (`data` or `gpu`),
     `base` (`project` or `minimal`), `isolation` (`reset`, one replay editor for all
     runs, or `restart`, one per run), `timeout_s` (1-600, default 60),
     `declared_requires`, `declared_read_only`, `equivalence_ignore` and `compare`.

   The result is `{staging, addon, op, route, equivalent, comparisons, requires,
   annotations, samples}`. `samples` reports each sample's `undo_check` and
   `dialogs_seen`. A sample that failed makes the job fail with `record_failed`, and
   `details.samples` says which and why. Nothing is saved yet.
3. **Save.** `addons_adapter_save {addon, staging, target?, replace?}` writes the staged
   recording in a write transaction: `res://rah/adapters/<id>/` for `target: "project"`
   (the default) or `res://addons/<folder>/rah_adapter/` for `"shipped"`. It returns
   `{written, target, root, op, route, files, shadowed, state, tool}`. An existing op is
   `exists` unless `replace: true`. A recording that contains a local system path is
   refused (`local_path`). Handoff carries the adapter like any other project file.
4. **Verify.** `addons_adapter_verify {addon, op?}` (a job) replays the recordings and
   returns `{addon, ops: [{op, state, diff?}], replay}`. A freshly saved op is already
   `verified` when the add-on has not changed since it was recorded; verify after any
   add-on change, and whenever a tool answers `adapter_unverified`.

**Method or button.** The `route` is decided by the recording, not by you.

- `method`: on every sample the bound method wrote the same files and left the same
  editor history, settings, errors and side effects as the button. The existing
  generated tool stays as it is, is now backed by the recording, and is called as
  before.
- `button`: something differed (a typical case: the button records an undo action and
  the method does not), there is no `binding`, or `route_policy` is `button`. RAH
  registers the tool `<addon>_<op>`, which replaces a generated tool of the same name.
  Calling it replays the recorded steps on the add-on's real controls with your
  arguments, in a write transaction (`save: true` by default). No add-on logic is
  copied. Its result is `{changed, history, dialogs, ui_restored}`. It refuses a
  target scene with unsaved changes (`conflict`, `reason: "unsaved_scene"`), and only
  one adapter call runs at a time (`busy`).

`comparisons` lists the differences per sample. `.tscn` and `.tres` files are compared
after normalizing random UIDs and sub-resource ids; other files byte for byte; `compare`
maps a file glob to `bytes`, `normalized`, `exists` or `ignore`. A difference in
`editor_history`, `log`, `settings` or `side_effects` that truly does not matter can be
listed in `equivalence_ignore` with a reason; the tool then carries it in
`_meta["rah/verified_differences"]`. Do not use that to force a `method` route: tell the
person what differs and let them decide.

**Measured side effects.** While recording, RAH measures what the button changed: the
workspace, the isolated user data and temp folders, and on Windows short-lived files and
every child process. `requires` is what you declared plus what was measured
(`external_process`, `external_side_effects`, `gpu`, `restart`); `network`, `person` and
`secrets` cannot be measured and must be declared. `annotations` are derived the same
way: an op you declared read-only that wrote something is not read-only.

**States.** `addons_list` reports `adapters: {source, ops: [{op, source, route, state,
tool, diff?}]}` per group. Only a `verified` op is callable.

| State | Meaning | What to do |
|---|---|---|
| `unverified`, `verifying` | Not checked against the current add-on yet. The tool answers `adapter_unverified`. | Run `addons_adapter_verify`, or wait for the job already running. |
| `verified` | The recordings replay as recorded. | Call the tool. |
| `mismatch` | The button or method no longer gives the recorded result. `diff` lists the differences. | Report it. Record again only if the new behaviour is right. |
| `ui_changed` | A control moved, was renamed or changed; `diff` names nearby candidates. | Draft again and record again with the new locators. |
| `unknown_dialog` | A dialog the recording does not answer (or a native one) appeared. | Record again with a handler, if the dialog is expected. |
| `interrupted`, `error` | The replay was cancelled or could not run. | Read `diff`, then verify again. |
| `hung` | A call or replay timed out, or the editor restarted during a button call. | Run `addons_adapter_verify`. Record again if it hangs once more. |

Restarting the editor or changing releases keeps a `hung` verdict for
the same recording and add-on fingerprint. Check the op in `addons_list`
even if the previous editor already consumed the one-time notice.
Pass the affected `addon` and `op` to `addons_adapter_verify` and wait
for a successful result before calling the tool again.

In every state but `verified` the tool is disabled: a call answers `adapter_unverified`
or `adapter_mismatch` with `addon`, `op`, `tool`, `state`, `diff` and a
`recommendation` naming the tool to run next.

**After an add-on update.** Each op is pinned to the add-on's `plugin.cfg` version, a
hash of its files, the bound manifest entry, the Redot and RAH builds and the adapter's
own files. When any of these changes, the op drops to `unverified` and its tool stops
working at once, before you can rely on stale behaviour. `addons_enable` then returns
`adapter_jobs: [{addon, op, job}]` for the verification jobs it started, and a notice
tells you. Wait for the job, read `job_result`, and check `addons_list`. If the result
is a mismatch, the add-on changed what that button does: tell the person, quoting the
`diff`. RAH never records again on its own, and neither should you without the person's
agreement, because a new recording accepts the new behaviour as correct.

**A mismatch at call time.** A verified `method`-route tool is also checked when you
call it: if your canonical arguments equal a recorded sample's and the sample's pre-call
declared fixture hashes still match, the call's whole workspace file delta (paths the
recording marks `compare = "ignore"` are dropped first, compared in both directions so
missing expected deltas and unexpected extra writes both count), observation completeness,
and its error state are compared with the recording. On a difference the
result still returns and carries `recommendations: [{kind: "verified_adapter", action:
"rerecord" | "verify", addon, op, tool, sample, reason, differences}]` (`"verify"` when
only the workspace scan was incomplete). The op is now `mismatch`
and further calls are refused. Pass the recommendation on, as above.

**Limits.** Equivalence is proven on the recorded samples only. Network use is declared,
not measured. Context menus, drag and drop, viewport gestures, OS-native dialogs and
steps that need a person (a browser sign-in) cannot be recorded. Child processes and
short-lived files are measured on Windows only.

## Release limits

The Windows x86-64 package targets Redot 26.3 stable. Run the launcher and
editor from the same package. Use a trusted project. Its scripts and native
add-ons can run with your user permissions even in a sandbox copy.

The verified adapter bridge handles add-on controls. General stock editor
actions (`action_list` and `action_execute`) are research only. Check
`tools/list` before proposing a workflow and use the dedicated tools above.
