# Plaques au prénom

Ces plaques n'ont pas de trou : elles se collent **sur la tête du bouton**, et la forme devient le bouton, comme le nuage du modÃ¨le Nuage. Le prénom y est en relief.

- Le centre du prénom tombe sur le centre du bouton : c'est là qu'on colle.
- Au repos, la tête du bouton dépasse de la façade de 1 mm, donc la plaque flotte à 1 mm de la façade.
- Deux couleurs : la plaque et son liseré dans la **couleur du motif**, le prénom dans la **couleur du châssis**.

Les numéros de motif sont ceux de la commande Stripe et de `docs/configurator.js` :

| N° | Plaque |
|---|---|
| 6 | Ovale |
| 7 | Nuage (le nuage seul, sans l'étoile ; aussi la plaque du modèle Nuage) |
| 8 | Étoile à 8 branches |
| 9 | Arche (mihrab) |

## Fabriquer la plaque d'une commande

La commande indique par exemple : « Motif 6 « Ovale » (Or) · Prénom « Sarah » ».

```bash
/Applications/Xcode.app/Contents/Developer/usr/bin/python3 plaque.py ovale "Sarah"
```

- Le script écrit trois fichiers sur le Bureau. Regardez l'image avant d'imprimer.
  - `plaque-ovale-Sarah-1-plaque.stl` : la plaque, dans la couleur du motif ;
  - `plaque-ovale-Sarah-2-prenom.stl` : le prénom, dans la couleur du châssis ;
  - `plaque-ovale-Sarah.png` : l'image de contrôle.
- Ouvrez les **deux STL ensemble** dans AnycubicSlicerNext (sélectionnez-les tous les deux au moment d'importer). Répondez oui quand il propose d'en faire un seul objet à plusieurs pièces, puis donnez au prénom le filament du châssis.
- La pièce s'imprime à plat, fond sur le plateau. Le prénom commence à 0,68 mm, au-dessus du fond.
- Pour écrire ailleurs que sur le Bureau, réglez la variable `SORTIE` : `SORTIE=dossier python3 plaque.py …`.
- **Le prénom d'un client ne va jamais dans le dépôt**, qui est public.

## Le texte

Le prénom est mis en forme par CoreText, avec `texte_contours.swift` (macOS). Les lettres arabes se lient donc correctement.

La police est **Amiri Bold**, la même que l'aperçu du site.

Le prénom prend la plus grande taille qui tient dans la zone de la plaque (`PLAQUES` dans `plaque.py`). S'il mord encore sur le liseré (coins du nuage ou de l'étoile), le script le réduit un peu.

Le site fait le même calcul et prévient le client quand les lettres feraient moins de 5 mm.

## Mettre à jour le site

Si vous changez une forme ou une zone du prénom :

```bash
/Applications/Xcode.app/Contents/Developer/usr/bin/python3 plaque.py --site
```

Cette commande réécrit `docs/plaques/*.glb` (les plaques sans prénom, pour l'aperçu 3D) et `docs/motifs/motif6.png` à `motif9.png`.

Le modèle Nuage du site (`docs/nuage.glb`) est exporté à part, par un script gardÃ© hors du dÃ©pÃ´t (`export_site.py`). Si vous changez la plaque 7, refaites-le aussi.

Reportez aussi les zones dans `PLAQUES` de `docs/configurator.js`.

## Police

`Amiri-Bold.ttf` : Copyright 2010-2022 The Amiri Project Authors (https://github.com/aliftype/amiri).

Elle est distribuée sous la SIL Open Font License, version 1.1 : https://openfontlicense.org
