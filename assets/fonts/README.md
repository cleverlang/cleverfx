# Fonts

`Sora-Regular.ttf`, `Sora-SemiBold.ttf` and `Sora-Bold.ttf`: static instances (wght 400, 600
and 700) of the Sora variable font used by the CleverLang site, made with fontTools
`varLib.instancer`. Copyright 2019 The Sora Project Authors (https://github.com/sora-xor/sora-font).

`JetBrainsMono-Regular.ttf`: Copyright 2020 The JetBrains Mono Project Authors
(https://github.com/JetBrains/JetBrainsMono).

Both are licensed under the SIL Open Font License, Version 1.1 (https://openfontlicense.org).
Add the licence text as `OFL.txt` before redistributing these files outside this repository.

`tools/gen_faces.sh` (run by `tools/build.sh`) reads them with the CleverLang `font_bake` tool
and writes `src/font/faces_data.clvr`, which the canvas2d MSDF atlas and `text3d` both use.
Scenes need no font files at runtime.
