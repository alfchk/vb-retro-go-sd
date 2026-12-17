# Virtual Boy pour la Game & Watch (Retro-Go SD) — en cours

Un core Virtual Boy pour Retro-Go SD, basé sur Beetle VB (Mednafen).
Première version : l'émulation est complète mais le processeur du Virtual Boy
(NEC V810) est encore interprété. La vitesse dépendra du jeu ; le recompilateur
V810 → Thumb-2 viendra ensuite.

## Utilisation

- **Le core :** `vb.bin` dans `/cores/`.
- **Les jeux :** `.vb` dans `/roms/vb/`. Pas de BIOS : le Virtual Boy n'en a pas.
- **L'écran :** l'œil gauche, en rouge comme sur la console, réduit de 384 à
  320 pixels de large (une colonne sur six est retirée).
- **Les boutons :**
  - la croix est la croix gauche du Virtual Boy ;
  - A et B sont A et B ;
  - GAME est START, TIME est SELECT ;
  - sur la console Zelda, START et SELECT sont les gâchettes R et L.
  - La croix droite n'est pas encore accessible.
- **Les sauvegardes :** la RAM de la cartouche va dans `/data/vb/<jeu>.sav`,
  une seconde après que le jeu l'a modifiée.
- **Les états de Retro-Go** (Save & Continue, Reload…) sont gérés.
- **Le menu :** « Reset », et « Speed » : la vitesse sur les deux dernières
  secondes (100 % = pleine vitesse).

## Compilation

    make            # vb.bin (arm-none-eabi-gcc dans le PATH)
    make host       # host/vb_host : la même machine sur PC

`host/vb_host jeu.vb dossier "300 600" [384|320] [images où appuyer sur START...]`
écrit l'œil gauche aux images demandées (PGM) et le son (WAV).

## D'où vient le code

- `src/mednafen/` : Beetle VB (libretro/beetle-vb-libretro, commit 3d8052c),
  GPL v2 (voir `COPYING`). Modifications marquées `vb-retro-go-sd` / `VB_GW` :
  carte mémoire du V810 réduite à 27 bits d'adresse (8 Ko au lieu de 256 Ko),
  ROM utilisée là où elle est (dans la flash), sortie 8 bits pour l'écran de la
  console, plus d'anaglyphe (260 Ko de tables), états écrits directement dans
  le fichier.
- `src/vb_machine.cpp` : le `libretro.cpp` de Beetle VB sans libretro.
- `src/main_vb.c` : la partie console.
- `sdk/` : le SDK de megacd-retro-go-sd (voir `SDK_VERSION`).

Sur PC, l'émulation donne exactement les mêmes images que Beetle VB (une image
de décalage : la console affiche l'image pendant que la suivante est calculée).
Seule la luminosité peut différer pendant un fondu.
