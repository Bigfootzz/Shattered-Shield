# Magi effects (Flamestrike proof, Dec 8, 2026)

`flamestrike.efkefc` is a STAND-IN, not authored fire art: it is a copy of the
bundled Effekseer sample `Laser01.efkefc` (from the vendored 1808 release,
`Examples/Resources/`), renamed. It was chosen deliberately because it is a
directional beam, so the up-axis fix (+90deg about X) is visible: if the
rotation is right the beam shoots straight up from the ground target; if it
is wrong the beam points sideways or down. A radial burst would not test the
rotation. The `Texture/` dir is the sample's shared textures, copied
unchanged so the effect's relative texture paths resolve.

The pipeline proof (load, play at the Flamestrike target, land, stop,
render) is what matters here. Real authored Flamestrike fire art replaces
this file later; the hook and wiring do not change.
