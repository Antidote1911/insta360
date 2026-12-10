# insv360

[Read in English](README.md)

insv360 réunit les images des deux objectifs de l’Insta360 X5 en une vidéo à 360°, avec le son de la caméra. Sous Linux, vous pouvez exporter tout un enregistrement pour le monter dans DaVinci Resolve, ou choisir quelques passages et les réunir en une vidéo.

Le programme a été testé avec des fichiers `.insv` de la X5 en mode **vidéo 360 standard** (firmware v1.10.7). La compatibilité avec les autres modèles et modes de prise de vue reste à vérifier.

![Fenêtre principale d’insv360](docs/screenshot.png)

## Compiler et lancer le logiciel

Depuis le dossier du projet, lancez les commandes suivantes une fois les [dépendances pour Linux](TECHNIQUE.md#compilation) installées.

```sh
./build.sh
./build/insv360
```

La première compilation inclut la bibliothèque d’assemblage fournie avec le projet. Pour les lancements suivants, il suffit d’exécuter `./build/insv360`.

## Exporter une première vidéo

Au premier lancement, l’interface est en anglais. Dans la barre du haut, ouvrez **Language** et choisissez **Français**. La fenêtre passe immédiatement en français. Le logiciel mémorise ce choix pour les prochains lancements ainsi que pour l’aide et les messages en ligne de commande.

1. **Ajoutez votre vidéo.** Glissez le fichier `.insv` dans la fenêtre ou cliquez sur **Ajouter…** dans le panneau **Médias**. Cliquez sur son nom pour l’afficher au centre.
2. **Cliquez sur Exporter**, en haut à droite, pour ouvrir la fenêtre **Réglages d’exportation**. Pour un premier montage, gardez **ProRes 422 LT**, la résolution **Correspondre à la source** et l’audio **Piste d’origine (copie)**. Laissez le champ **Dossier** vide pour enregistrer le résultat à côté de l’original.
3. **Cliquez sur Lancer l’exportation** dans cette fenêtre. Avec la timeline vide, les vidéos sélectionnées sont exportées en entier. Par exemple, `Balade.insv` donne `Balade_360.mov` en ProRes ou `Balade_360.mp4` en H.265 ou H.264.

Si deux enregistrements portent le même nom dans des dossiers différents, laissez **Dossier** vide pour que chacun soit exporté à côté de son original. Les deux exports auraient le même nom dans un dossier de destination commun.

## Regarder autour de soi

Appuyez sur **Espace** pour lire la vidéo ou la mettre en pause. Avec **Vue recadrée** cochée, faites glisser l’image pour regarder autour de vous, utilisez la molette pour zoomer et double-cliquez pour revenir à la vue de départ. Décochez la case pour voir le panorama entier à plat.

**L’export contient toujours la vidéo à 360° complète.** Vous pouvez donc explorer la scène ou couper le son avec le bouton haut-parleur pendant l’aperçu. Pour produire un fichier silencieux, choisissez **Sans audio** dans les réglages d’export.

## Garder un passage ou assembler plusieurs extraits

La **timeline**, en bas de la fenêtre, contient les passages qui seront exportés, dans leur ordre de lecture.

1. Placez le curseur au début du passage et appuyez sur **I** (entrée). Déplacez-le à la fin et appuyez sur **O** (sortie). Les flèches **←** et **→** déplacent le curseur d’un dixième de seconde.
2. Cliquez sur **Ajouter à la timeline**. Répétez ces gestes pour les autres passages, y compris ceux d’une autre vidéo. Pour ajouter une vidéo entière, cliquez sur le même bouton sans poser de marques.
3. Utilisez les flèches de la timeline pour changer l’ordre des extraits. Un double-clic sur un extrait permet de le revoir.
4. Cliquez sur **Exporter** pour ouvrir les réglages. Laissez **Assembler la timeline en une seule vidéo** décoché pour obtenir un fichier par extrait (`Balade_360_01.mov`, `Balade_360_02.mov`…). Pour réunir plusieurs extraits, cochez cette option. Cliquez ensuite sur **Lancer l’exportation**. Le montage prend le nom du premier enregistrement, par exemple `Balade_360_montage.mov`.

Pensez à exporter vos extraits avant de fermer l’application. La timeline est effacée à la fermeture.

## Choisir les réglages utiles

| Ce que vous voulez faire | Réglage |
|---|---|
| Monter la vidéo dans DaVinci Resolve | **ProRes 422 LT** est le format par défaut. **ProRes 422 HQ** conserve davantage de détails et prend plus de place. |
| Obtenir un MP4 | Choisissez **H.265** ou **H.264**. Le **Débit binaire** règle la taille du fichier pour une même durée. |
| Garder l’horizon droit pendant un trajet | Le mode par défaut, **FlowState + verrouillage de direction**, suit les virages de la caméra en adoucissant les mouvements. Pour garder une direction fixe même quand la caméra tourne, choisissez **FlowState**. |
| Réduire une image dédoublée à la jonction des objectifs | Si un visage ou un objet très proche traverse la jonction, essayez **Sujets proches (flot IA affiné)** et vérifiez le passage dans l’aperçu. |

Le bouton **Rétablir les réglages du test** remet la stabilisation et l’assemblage à leurs valeurs de référence. Pour automatiser des exports, consulter les options de compilation ou retrouver les comparaisons avec Insta360 Studio, voir la [référence technique en anglais](TECHNIQUE.md).

## Licence

insv360 est distribué sous [licence MIT](LICENSE). La bibliothèque [MNN](https://github.com/alibaba/MNN) fournie dans `third_party/MNN` est sous licence Apache 2.0.
