# Mystical Amplification weapon glow (2026 client)

In older clients (e.g. Ragexe 2011-01-18), Mystical Amplification (`HW_MAGICPOWER`) makes the caster's weapon
blink brightly. In the 2026-02-19 client the status still works, but the weapon never glows; `@effect 382` shows
nothing either. This note explains why and how the `MagicPowerGlow` plugin restores it.

## How the glow works

Every client does the same thing up to the final draw:

1. `EFST_MAGICPOWER` (status change), `OPT3_LIGHTBLADE` (option packet) or the `HW_MAGICPOWER` skill launches
   effect `EF_LIGHTBLADE` (382) on the actor. Old copies are deleted first.
2. `CRagEffect::OnProcess`, case `EF_LIGHTBLADE`, sets bit `4` in the parent's `render.flags`.
3. `CPc::ApplyLayerEffects` (2011: `sub_62C690`), for layer `5` (`SPRITE_LAYER_WEAPON`) with that bit set,
   draws the weapon quad once more with blend `5` (additive), every other call (`render.blinkSkipped`):

   ```cpp
   if ((this->render.flags & 4) != 0 && layer == 5) {
     if (!this->render.blinkSkipped) {
       this->DrawQuad(*quad, palette, layer, 0.0f, 0.0f, 0);   // blend = 5: additive
       this->render.blinkSkipped = 1;
     } else {
       this->render.blinkSkipped = 0;
     }
   }
   ```

The 2011 and 2026 code paths above are identical (checked in IDA for 2011, in rodecomp for 2026).

## Why it is invisible in 2026

The 2026 client no longer draws sprite layers as it goes. `SpriteLayerRenderer::DrawLayer` calls
`ApplyLayerEffects` and then **queues** the layer (`SpriteLayerRenderer::QueueQuad`, a `std::map` keyed by
layer priority). All queued layers are drawn at the end of `SpriteLayerRenderer::Render`
(`DrawQueuedLayers`, inlined), each with its index as depth offset.

The additive copy from `ApplyLayerEffects` is still drawn **immediately**, so it is drawn *before* the normal
weapon, which then covers it. The glow is lost.

## Fix

The fix is a plugin hook, with no byte patch (`Plugins/Graphics/MagicPowerGlow/Plugin.cpp`):

- `SpriteLayerRenderer::QueueQuad`: remember which image is the weapon layer for this renderer.
- `SpriteLayerRenderer::Render`: after the original has drawn the queue, if the player has render flag `4`,
  draw the queued weapon quad **again** with blend `5`, at the weapon's own depth index.

```cpp
void RenderDetour(const float* matrix, int blendMode, char blendVariant) {
  g_weaponOwner = nullptr;
  (this->*g_render)(matrix, blendMode, blendVariant);
  if (g_weaponOwner != this || !this->pc || (this->pc->render.flags & 4) == 0 ||
      (GetTickCount() / kBlinkMs) % 2 != 0) return;
  int depth = 0;
  for (auto it = this->quads.begin(); it != this->quads.end(); ++it, ++depth) {
    if (it->second.quad.image != g_weaponImage) continue;
    this->pc->DrawQuad(it->second.quad, it->second.palette, 5, 0.0f, 0.0f, depth);
    break;
  }
}
```

Two details matter:

- **Draw over the solid weapon, don't replace it.** Switching the queued weapon itself to blend 5 makes it
  see-through (additive adds to the floor behind it) instead of glowing.
- **Blink on a timer, not per frame.** The original toggles every frame. At a few hundred FPS that blends into a
  steady tint. `kBlinkMs = 33` reproduces the original's every-other-frame rhythm at 60 FPS.

Reusing the weapon's depth index keeps layers in front of the weapon (body, shield) covering the glow.

## Using it

Install the `MagicPowerGlow` plugin (category Graphics). Its only setting, `Glow`, is on by default. Test with
`@effect 382` or by casting Mystical Amplification.
