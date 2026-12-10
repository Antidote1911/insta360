# À faire

## Vitesse d'export

Mesures du 9 décembre 2026 (passage 5:00–8:00 de `VID_20260712_131855_00_004.insv`, réglages du test,
Ryzen 9 7950X + RTX 4080 SUPER) : 30,2 images/s en 4K ProRes LT, soit 10,3 ms de décodage, 12,6 ms de
mesure du flot IA et 10,2 ms de rendu par image, à la suite sur un seul fil. Lors de ce test initial,
la mise en file des images pour l'encodage prenait un temps négligeable en ProRes comme en H.265.

- [x] 1. Plusieurs exports en même temps (vidéos ou clips de la timeline) : automatique dans l'interface
      (deux à la fois dès qu'il y en a deux, sans réglage), `--jobs auto` par défaut en ligne de commande
      (même règle) ou `--jobs n` (1 à 8). Lors du test, chaque export avait un chemin de sortie distinct
      et les fichiers obtenus étaient identiques à ceux des exports successifs.
      Mesuré après les points 2 et 3, sur quatre morceaux d'une minute en 4K ProRes LT :
      49,3 images/s un par un, 63,3 à 2, 67,2 à 3, 57,2 à 4 (au-delà de 3, on y perd).
- [x] 2. Décoder dans un fil séparé (`PairQueue` dans `Exporter.cpp`).
- [x] 3. Réutiliser au rendu les textures déjà chargées pour mesurer le flot de la même paire d'images
      (`selectSrc` dans `StitchRenderer.cpp`).
      Points 2 et 3 ensemble : 30,2 → 51,5 images/s sur le passage 5:00–8:00 en 4K ProRes LT ; export
      complet du clip de test identique au bit près à l'export d'avant. Le profil de ce passage indiquait
      12,9 ms avant le rendu (flot IA compris) et 6,4 ms de rendu par image.
- [x] 4. Garder l'image sur la carte graphique du décodage au rendu (NVDEC → OpenGL par l'interop
      CUDA / OpenGL, `uploadCuda` dans `StitchRenderer.cpp`). Les images passent par la mémoire centrale
      si le test initial de partage échoue, si « Égaliser l'exposition » est coché ou si
      `INSV360_GPU_FRAMES=0`. Sur le clip de test, les deux chemins ont produit des fichiers identiques au bit près.

Mesures après les quatre points (même passage, images/s ; entre parenthèses, la valeur de départ) :

| Export | Un seul | 2 à la fois | 3 à la fois |
|---|---|---|---|
| 4K ProRes LT | 60,1 (30,2) | 97,1 | 73,4 |
| 4K H.265 | 83,6 (34,3) | | |
| 8K ProRes LT | 29,7 (19,8) | | |
| 8K H.265 | 28,0 (27,2) | | |

Limites relevées sur ce passage après les quatre optimisations

- [ ] En 4K ProRes LT, chronométrer séparément l'attente des images décodées, la mesure du flot IA et
      son lissage. Les 9,9 ms par image couvrent tout l'appel à `SeamWindow::next`, affiché comme
      « décodage » par `INSV360_PROFILE`. Le réseau MNN utilise le processeur avec quatre fils
      (`MNN_FORWARD_CPU` dans `AiFlow.cpp`). Le rendu avec relecture de l'image prenait 6,7 ms.
- [ ] 8K ProRes LT : le rendu et la relecture de l'image vers la mémoire centrale (22,6 ms par image).
- [ ] En 8K H.265, mesurer l'effet d'un préréglage NVENC plus rapide sur le débit d'export et la qualité
      à débit vidéo égal. Avec `p5`, le fil de rendu consacrait 15,4 ms par image à la mise en file
      pour l'encodeur, attente d'une place libre comprise. `Exporter.cpp` fixe `p5` et `tune hq`.
- [ ] « Égaliser l'exposition » fait encore repasser les images décodées par la mémoire centrale
      (la mesure n'est pas faite sur la carte graphique).

## Fiabilité de l'export

- [ ] Détecter les chemins de sortie identiques avant de lancer un lot, dans l'interface et en ligne de
      commande. Avec un dossier de sortie commun, `a/clip.insv` et `b/clip.insv` peuvent tous deux
      écrire dans `clip_360.mov`, y compris simultanément.
- [ ] Reprendre l'export via la mémoire centrale si une copie CUDA / OpenGL échoue après le test
      initial de partage. Aujourd'hui, un échec de `uploadCuda` à ce stade interrompt l'export.

## Interface

Fait le 9 décembre 2026 : réglages du test par défaut et bouton pour les rétablir, fenêtre organisée comme
un logiciel de montage (médias, moniteur, inspecteur et timeline, avec mémorisation des tailles
des panneaux), moniteur avec lecture et images par seconde, vue recadrée dirigée à la souris ou par les
réglages cap / site / champ de vision de l'inspecteur, sélection entrée / sortie (touches I et O),
timeline de clips (déplacer, retirer, revoir par double clic), assemblage en une seule vidéo, deux exports
à la fois dès deux clips.

- [x] Son pendant la lecture : bouton haut-parleur à côté des commandes de lecture (barré quand le son
      est coupé, choix retenu), `AudioPreview.cpp`. Le son suit l'horloge de l'image ; si le rendu
      descend sous la cadence de la vidéo, il est recalé à chaque demi-seconde de retard (saccades).
- [ ] Vue recadrée : autres projections de Reframe360 (petite planète, fisheye) et roulis (la vue n'a
      que cap, site et champ de vision, en projection rectiligne 16:9).
- [ ] Exporter la vue recadrée elle-même (aujourd'hui l'export est toujours la vidéo 360 complète).
- [ ] Conserver les clips de la timeline à la fermeture et les restaurer au lancement.
- [ ] Respecter la taille de fenêtre mémorisée. Après `restoreGeometry` dans `MainWindow.cpp`,
      `main.cpp` impose à nouveau 1400 × 820 avant l'affichage.
- [ ] Retenir aussi la vue du moniteur (case « Vue recadrée », cap, site, champ) et les décalages de
      cap / site / roulis, le fondu et le rolling shutter, qui reviennent à leur valeur par défaut à
      chaque lancement.
- [ ] Mémoriser les choix « Décodage matériel (NVDEC) » et « ProRes : encodeur prores_ks (plus lent) ».
      Au lancement, le décodage matériel est activé et `prores_ks` est décoché.
- [ ] `kMaxParallel = 4` dans `MainWindow.h` : quatre surfaces d'export sont créées alors que
      l'interface n'en utilise jamais plus de deux.
