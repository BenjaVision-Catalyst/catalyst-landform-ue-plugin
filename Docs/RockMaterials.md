# Rock material bindings

## FirstPlanet palette

Enable **Geology → Rock**, expand it and choose **Use FirstPlanet materials**.
This replaces the unit list, competent and interbed references, and occurrence
rules in one undoable edit. The current planet and Rock seeds, metric bed
settings and other planet sections stay in place. Opening the editor alone
leaves a saved recipe untouched. Save an authored planet to keep the selection.

The preset uses seven continuous bed materials. Granite is the competent
unit and basement, slate supplies interbeds, and sandstone, limestone,
marble, quartzite and basalt share the rest of the sequence. The other
27 materials are local. For example, quartz veins and cassiterite pockets
occur in granite. Flint occurs in limestone. Loam and river gravel can
occur over several beds. Scheelite, rutile and bastnaesite are absent.

Each local rule names an existing unit and optionally one bed host.
Use unique unit names and IDs. Units without rules are bed candidates.
The compact bed index allows up to 256 units. Local forms use a seeded
body-space field with spacing and thickness controls in metres. For veins,
lenses and pockets these are noise scale and width controls, not exact
physical dimensions. Surface rules use thickness as a depth limit from
the generated exterior. For surface material use the scene geology or
material query, which supplies that depth. Bare Rock point queries have
no exterior context and return the underlying geology.

The preset is a first distribution pass. Host and depth constrain the
selection. River channels, chemical enrichment, regional supply targets,
regeneration and individual mineable pickups are outside this pass.
Several materials share provisional artwork. Inspect the physical unit
name and ID to distinguish them.

## Artwork

Rock's expanded details in the Planet editor own the material for each geological
unit. **Exposed rock material** is a native dropdown populated from the configured
surface library. Selecting another material commits its ID and revision together.
**Use rock materials** explicitly binds the strong, mixed and weak unit roles to
`StrongRock`, `MixedRock` and `WeakRock`. The action is one Undo step.

These are solid-rock appearance classes, not newly asserted lithologies. They
reuse the packaged rock-face scan with different tint, roughness, detail and
physical texture scale. Weak buried beds no longer need to look like loose soil
in newly created planets. These starter materials are not claimed to be measured
limestone, dolostone or shale scans. Geological identity remains in each unit.

New planets require these bindings in the configured library; a missing binding
rejects creation instead of silently falling back to another model. Opening a
planet does not apply an editing action. `Rock`, `Scree` and `Soil` are current
fallback ground surfaces used when Rock is disabled, not compatibility aliases
for the three bedrock materials. A project-owned library may provide the current
required bindings with different artwork. Explicit rebinding is validated before
mutation.

There is one current metric rock profile. Retired profile tags are rejected; no
older geology implementation or automatic migration is provided. Product version
1 will mark the first supported release. Current authoring work is preserved,
including the user's open unsaved editor session.

Rebinding changes only surface IDs/revisions. Bed contacts, seeds, unit/stratum
GUIDs, lithology, fracture/dissolution, resistance and erodibility remain exact.
Native VPP Surface Types/MegaMaterial receive the same canonical classification.
Slope/height/noise
fallback rules formerly shown in Surface are retained in Planet Advanced and
apply when Rock is disabled. They do not implement biome cover.

The accepted [ownership/composition contract](GeologyAndMaterials.md) records the
implemented [landform-deposit composition](LandformDeposits.md), followed by
biome-cover and mining/resource stages. Ordinary
review/test planets remain transient and unsaved. The material-building script
only saves the explicitly named plugin product assets.
