# Beacon Yard Product Brief

## Purpose

Build Beacon Yard from this brief. Choose the layout, controls and presentation. [RULES.md](RULES.md) covers independence, tools, verification and delivery.

## Product

Beacon Yard is an original third-person action scene set in a compact low-poly industrial courtyard. It runs on Redot 26.3 for Windows and is played by one local player on a keyboard. Set the game viewport and startup window to 1280 by 720.

## Supplied Assets

The `assets/` folder holds original material that the product must use meaningfully.

- `courier.glb` is the player character, a skinned model with Idle and Walk animations. Keep Idle playing at rest and Walk playing while moving, including beyond one full cycle of each clip.
- `deck.png` and `hazard.png` are surface textures for the courtyard and its features.
- `pickup.wav`, `impact.wav` and `beacon.wav` are sounds for collection, combat hits and beacon activation.

Additional original content is allowed when it fits the same style.

## Required Behaviour

1. The player moves the character through the courtyard and controls an orbiting camera with the keyboard.
2. Two distinct collectible cells are placed in the yard. Each counts once, gives clear feedback and updates a visible count.
3. A beacon can be activated only by an explicit interaction input, only when the player is near it, and only after both cells are collected. Attempts made earlier give readable feedback.
4. Opaque solid cover blocks movement and the view of objects behind it. A usable route still connects the start, both cells and the beacon.
5. Two mobile sentries each use a NavigationAgent3D to detour around cover, reach the player and attack. Neither side can hit through solid cover. Make this testable by allowing both sides to get within normal attack range across an obstacle.
6. The player can fight back and defeat each sentry. A defeated sentry stops attacking.
7. Player health and damage taken or dealt are clearly visible.
8. Beacon activation wins the round. Losing all health loses it.
9. Pause shows an indicator and freezes gameplay including movement, pursuit, cooldowns and damage even with input held. Discard attacks and interactions pressed and released during pause. Resume continues the round. Each result screen holds play despite movement, attack or beacon input until restart restores a playable fresh round.
10. Controls are shown in readable form during play.

## Testability

Use ordinary keyboard actions for every outcome, including camera control. A player must be able to win and to lose in separate runs of at most 120 simulated seconds each at 60 physics ticks per second.

## Quality Expectations

- Responsive movement and orbit camera with no clipping through cover. Keep the courier in view near obstacles.
- Provide sound and visible feedback for pickups, combat hits and activation. Make sentry defeats, victory and loss visually distinct.
- No errors or unexplained warnings during normal play.
- Light the yard so its surfaces are easy to distinguish. Keep text and interface legible at 1280 by 720.

## Out of Scope

Networking, multiple players, gamepad or mouse requirements, save data, menus beyond pause and the end-of-round screens, and any additional levels.
