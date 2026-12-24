# Menu fonts

Built into dinput8.dll as resources (`src/ui/fonts.rc`) for the in-game menu. Both are licensed under the
SIL Open Font License 1.1 (the license texts are in this folder); neither declares a Reserved Font Name.

| File | Family | Source |
|---|---|---|
| Cinzel-Bold.ttf | Cinzel (The Cinzel Project Authors) | google/fonts `ofl/cinzel/Cinzel[wght].ttf`, sha256 f4d83d34d1f6c741193e4acf4b3dff9531e5a67b6aa65228d00a7db72a4e0f34 |
| EBGaramond-Medium.ttf, EBGaramond-Bold.ttf | EB Garamond (The EB Garamond Project Authors) | google/fonts `ofl/ebgaramond/EBGaramond[wght].ttf`, sha256 ef9512f92f6d579e5dc75af59a5a4b1b8b47d2eda89e00b954d44520e5369027 |

Modifications: the variable fonts were instanced at one weight (Cinzel 700, EB Garamond 500 and 700) and subset to
Basic Latin, Latin-1 and a few punctuation marks with fontTools 4.65 (`varLib.instancer`, `subset`, hinting dropped).
