# Plaques au prénom pour la façade de l'AdhanBox (09/12/2026).
#
# Une plaque = une pièce imprimée dans la couleur du motif, avec le prénom en
# relief, COLLÉE SUR LA TÊTE DU BOUTON (pas de trou) : la forme devient le
# bouton, comme le nuage du modÃ¨le Nuage. Le centre du prénom est sur le
# centre du bouton : c'est là qu'on colle.
# Deux couleurs (Adel, 09/12/2026) : la plaque et son liseré dans la couleur
# du motif, le prénom dans la couleur du CHÂSSIS. Deux STL au même repère :
# les ouvrir ensemble dans le trancheur, en un seul objet à deux pièces.
# Quatre formes : ovale, nuage (celle du modÃ¨le Nuage), etoile (8 branches),
# arche (mihrab). Le prénom est mis en forme par CoreText (texte_contours.swift) :
# les lettres arabes se lient comme il faut. Police : Amiri Bold, la même que
# l'aperçu du site (docs/configurator.js, PLAQUES).
#
# Usage (python de Xcode, qui a manifold3d et trimesh) :
#   python3 plaque.py ovale "Sarah"        -> 2 STL (plaque, prénom) + image, sur le Bureau
#   python3 plaque.py nuage "مريم"         -> idem en arabe
#   python3 plaque.py --site               -> docs/plaques/*.glb (sans prénom)
#                                             + docs/motifs/motif6..9.png
# Le prénom d'un client ne va JAMAIS dans le dépôt : la sortie est sur le Bureau.
import json, math, os, subprocess, sys
import numpy as np
import manifold3d as m3
from manifold3d import CrossSection, Manifold, JoinType, FillRule

ICI = os.path.dirname(os.path.abspath(__file__))
DOCS = os.path.normpath(os.path.join(ICI, '..', '..', 'docs'))
POLICE = os.path.join(ICI, 'Amiri-Bold.ttf')
m3.set_circular_segments(96)

# Repère de la coque de série (mm) : façade X = 0, largeur Y 0..106, Z en haut.
CY = 53.0
Z_BOUTON = 38.0                 # centre du poussoir
# Au repos, la tête du capuchon de série dépasse de la façade de 1,0 mm
# (fusion_scripts/poussoir/cotes.py : X_CAP - T_MOYEU - L_TETE = 4,80 - 1,32 - 4,48) :
# la plaque collée dessus flotte à 1 mm de la façade.
SAILLIE = 1.0
E_FOND, E_RELIEF = 0.68, 1.48   # comme la plaque du modÃ¨le Nuage
BORD = 1.6                      # largeur du liseré en relief
# Les arcades commencent vers Z 69 : rien au-dessus de 66.

# Numéro de motif (référence de l'atelier, envoyé à Stripe) et zone du prénom :
# hauteur et largeur maximales (mm), centrée sur le bouton (v = Z_BOUTON).
# À reporter dans docs/configurator.js (PLAQUES) et commande_backend/api/checkout.js.
PLAQUES = {
    'ovale':  {'n': 6, 'nom': 'Ovale',  'h': 12.0, 'w': 37.0},
    'nuage':  {'n': 7, 'nom': 'Nuage',  'h': 10.0, 'w': 30.0},
    'etoile': {'n': 8, 'nom': 'Étoile', 'h': 12.0, 'w': 29.0},
    'arche':  {'n': 9, 'nom': 'Arche',  'h': 12.0, 'w': 29.0},
}


def nuage2d(l):
    c = [(-0.27, 0.0, 0.19), (0.0, 0.10, 0.27), (0.27, 0.02, 0.18), (-0.08, -0.02, 0.2), (0.13, -0.02, 0.2)]
    f = CrossSection.batch_boolean([CrossSection.circle(r * l).translate([x * l, y * l]) for x, y, r in c], m3.OpType.Add)
    f = f + CrossSection.square([0.56 * l, 0.2 * l]).translate([-0.28 * l, -0.19 * l])
    return f ^ CrossSection.square([2 * l, 2 * l]).translate([-l, -0.19 * l])


def khatim(r):
    """Étoile à 8 branches : deux carrés croisés, une pointe en haut."""
    c = CrossSection.square([r * math.sqrt(2), r * math.sqrt(2)], center=True)
    return c.rotate(45) + c


def arche2d(l, h_droit, fleche, n=64):
    """Arc brisé (mihrab) : deux arcs de cercle qui se rejoignent en pointe.
    Chaque arc a son centre sur la ligne des naissances, de l'autre côté."""
    c = (fleche ** 2 - l ** 2 / 4) / l          # décalage des centres
    R = l / 2 + c
    pts = [(-l / 2, 0), (l / 2, 0)]
    a_haut = math.atan2(fleche, c)              # angle du sommet vu du centre (-c, h)
    for t in np.linspace(0, 1, n):              # arc droit, centre à (-c, h_droit)
        a = t * a_haut
        pts.append((-c + R * math.cos(a), h_droit + R * math.sin(a)))
    for t in np.linspace(1, 0, n)[1:]:          # arc gauche, symétrique
        a = t * a_haut
        pts.append((c - R * math.cos(a), h_droit + R * math.sin(a)))
    return CrossSection([pts])


def ellipse(rx, ry):
    return CrossSection.circle(1.0, 128).scale([rx, ry])


def forme(cle):
    """Contour de la plaque en (u, v) façade, centré sur le bouton."""
    if cle == 'ovale':
        return ellipse(25, 18).translate([0, Z_BOUTON])             # 50 x 36, couché
    if cle == 'nuage':
        # le nuage du modÃ¨le Nuage (40 x 22,4), sans l'étoile ; le prénom
        # (sur le bouton) au milieu de la partie basse, la plus large
        return nuage2d(40).translate([0, Z_BOUTON - 0.5])
    if cle == 'etoile':
        return khatim(24).translate([0, Z_BOUTON])                   # 48 x 48
    if cle == 'arche':
        # 38 x 42 : le prénom en haut des pieds-droits, le sommet à 59 (< 66)
        return arche2d(38, 20, 22).translate([0, Z_BOUTON - 21])
    raise SystemExit('forme inconnue : %s (ovale, nuage, etoile, arche)' % cle)


def texte2d(texte, h_max, w_max):
    """Le prénom en contour 2D, mis en forme par CoreText, ajusté à la zone."""
    sortie = subprocess.run(['swift', os.path.join(ICI, 'texte_contours.swift'), POLICE, texte],
                            capture_output=True, check=True).stdout
    contours = json.loads(sortie)
    if not contours:
        raise SystemExit('aucune lettre dessinable dans « %s »' % texte)
    cs = CrossSection(contours, FillRule.NonZero)
    x0, y0, x1, y1 = cs.bounds()
    k = min(h_max / (y1 - y0), w_max / (x1 - x0))
    cs = cs.translate([-(x0 + x1) / 2, -(y0 + y1) / 2]).scale([k, k])
    return cs.offset(0.2, JoinType.Round, 2.0, 16), k * (y1 - y0)


def plaque2d(cle, texte=''):
    """(contour, liseré, prénom ou None, hauteur des lettres) en (u, v) façade."""
    # simplify : sans lui, l'ovale gardait des points à moins de 1e-8 mm les uns
    # des autres, que le trancheur fusionne en abîmant le maillage
    f = forme(cle).simplify(0.001)
    lisere = (f - f.offset(-BORD, JoinType.Round, 2.0, 16)).simplify(0.001)
    nom, hauteur = None, 0.0
    if texte:
        p = PLAQUES[cle]
        nom, hauteur = texte2d(texte, p['h'], p['w'])
        # La zone est un rectangle : dans un nuage ou une étoile, un coin de
        # lettre peut encore mordre sur le liseré. On réduit alors un peu.
        dedans = f.offset(-BORD - 0.3, JoinType.Round, 2.0, 16).translate([0, -Z_BOUTON])
        while (nom - dedans).area() > 0.05 and hauteur > 2.0:
            nom, hauteur = nom.scale([0.96, 0.96]), hauteur * 0.96
        nom = (nom.translate([0, Z_BOUTON]) - lisere).simplify(0.001)
    return f, lisere, nom, hauteur


def a_plat(cle, texte=''):
    """Les pièces à imprimer, fond sur le plateau, relief vers le haut :
    la plaque (couleur du motif) et le prénom posé dessus (couleur du châssis),
    sans volume commun."""
    f, lisere, nom, h = plaque2d(cle, texte)
    plaque = f.extrude(E_FOND) + lisere.extrude(E_RELIEF)
    prenom = nom.extrude(E_RELIEF - E_FOND).translate([0, 0, E_FOND]) if nom else None
    return plaque, prenom, h


def sur_facade(m):
    """(u, v, w) -> repère de la coque : X = -SAILLIE - w (collée sur la tête du
    bouton, vers le spectateur), Y = CY - u, Z = v."""
    return m.transform([[0, 0, -1, -SAILLIE], [-1, 0, 0, CY], [0, 1, 0, 0]])


def ecrire_stl(man, chemin):
    import trimesh
    me = man.to_mesh()
    trimesh.Trimesh(np.asarray(me.vert_properties)[:, :3], np.asarray(me.tri_verts)).export(chemin)


def vignette(cle, texte, chemin, taille=240):
    """Image de la plaque : fond doré, liseré plus clair, prénom dans la couleur
    du châssis (noir, le plus courant), avec une ombre portée."""
    from PIL import Image, ImageDraw, ImageChops
    fond, lisere, nom, _ = plaque2d(cle, texte)
    x0, y0, x1, y1 = fond.bounds()
    k = taille * 0.9 / max(x1 - x0, y1 - y0)
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    def px(pt, d=0):
        return (taille / 2 + (pt[0] - cx) * k + d, taille / 2 - (pt[1] - cy) * k + d)
    im = Image.new('RGBA', (taille, taille), (0, 0, 0, 0))
    def remplir(cs, couleur, d=0):
        # pair-impair : les boucles des lettres restent vides
        masque = Image.new('L', (taille, taille), 0)
        for poly in cs.to_polygons():
            un = Image.new('L', (taille, taille), 0)
            ImageDraw.Draw(un).polygon([px(q, d) for q in poly], fill=255)
            masque = ImageChops.difference(masque, un)
        im.paste(Image.new('RGBA', (taille, taille), couleur), (0, 0), masque)
    d = max(1, taille // 120)
    remplir(fond, (226, 186, 64, 255))
    remplir(lisere, (168, 128, 30, 255), d)
    remplir(lisere, (246, 214, 110, 255))
    if nom:
        remplir(nom, (120, 92, 22, 255), d)
        remplir(nom, (43, 43, 43, 255))
    im.save(chemin)


def site():
    """Plaques SANS prénom pour l'aperçu 3D (le site écrit le prénom par-dessus)
    et vignettes des boutons de motif."""
    import trimesh
    os.makedirs(os.path.join(DOCS, 'plaques'), exist_ok=True)
    for cle, p in PLAQUES.items():
        man, _, _ = a_plat(cle)
        me = sur_facade(man).to_mesh()
        v = np.asarray(me.vert_properties)[:, :3] * 0.001          # mètres, comme adhanbox.glb
        t = trimesh.Trimesh(v, np.asarray(me.tri_verts))
        t.export(os.path.join(DOCS, 'plaques', cle + '.glb'))
        vignette(cle, 'Nour', os.path.join(DOCS, 'motifs', 'motif%d.png' % p['n']))
        print(cle, len(t.faces), 'faces')


if __name__ == '__main__':
    if len(sys.argv) >= 2 and sys.argv[1] == '--site':
        site()
    elif len(sys.argv) == 3:
        cle, texte = sys.argv[1], sys.argv[2].strip()
        plaque, prenom, h = a_plat(cle, texte)
        dossier = os.environ.get('SORTIE', os.path.expanduser('~/Desktop'))
        base = os.path.join(dossier, 'plaque-%s-%s' % (cle, texte.replace(' ', '_')))
        ecrire_stl(plaque, base + '-1-plaque.stl')        # couleur du motif
        ecrire_stl(prenom, base + '-2-prenom.stl')        # couleur du châssis
        vignette(cle, texte, base + '.png', 600)          # à regarder avant d'imprimer
        b = plaque.bounding_box()
        print('%s : %.1f x %.1f mm, prénom haut de %.1f mm' % (cle, b[3] - b[0], b[4] - b[1], h))
        print('  %s-1-plaque.stl : couleur du MOTIF' % base)
        print('  %s-2-prenom.stl : couleur du CHÂSSIS' % base)
        print('Ouvrir les deux STL ENSEMBLE dans le trancheur, en un seul objet à plusieurs pièces.')
    else:
        print(__doc__ if __doc__ else '', 'usage : plaque.py <ovale|nuage|etoile|arche> "<prénom>"  |  plaque.py --site')
