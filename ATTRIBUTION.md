# Third-party material

The day and night Earth maps are adapted from [Solar System Scope's Earth
textures](https://www.solarsystemscope.com/textures/), licensed under
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). They were converted
to PNG and horizontally repositioned for this renderer. © Solar System Scope /
INOVE; use does not imply endorsement.

Population figures in `assets/cities.tsv` are based on United Nations,
Department of Economic and Social Affairs, Population Division (2025),
*World Urbanization Prospects: The 2025 Revision*, File 21, licensed under
[CC BY 3.0 IGO](https://creativecommons.org/licenses/by/3.0/igo/). Values are
mid-year 2025 DEGURBA urban-area estimates.

The bitmap font atlas and glyph metrics were extracted from the freeware
Screenomania Cities of Earth screensaver supplied to the project. The original
font family names and an explicit redistribution license have not been
identified. They are included on the repository owner's assertion that the
freeware distribution permits this use; downstream redistributors should make
their own assessment.

Solar position uses NOAA's fractional-year solar equations for declination and
equation of time, paired with a standard Greenwich Mean Sidereal Time (GMST)
approximation for the 3D starfield.

The offline Starlink constellation (`src/starlink.c`) is a deterministic,
self-contained procedural orbital-shell model (nominal altitude, inclination,
and plane spacing) computed locally with zero network access.
