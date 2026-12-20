// ═══════════════════════════════════════════════════════
    // CONFIGURATEUR 3D (three.js) — finitions mates
    // ═══════════════════════════════════════════════════════
    // Palette unique partagée entre le châssis et le motif.
    // Matériaux volontairement mats (rugosité élevée, metalness quasi nul) :
    // les reflets brillants écrasaient le relief des motifs.
    // Le chassis et le motif n'ont PAS la meme palette : ce sont deux stocks de
    // filament differents. Une seule liste partagee (jusqu'au 19/09/2026)
    // proposait des teintes qu'Adel n'a pas en bobine pour l'une ou pour
    // l'autre. Toute modification ici doit etre reportee dans
    // commande_backend/api/checkout.js, qui refuse ce qu'il ne connait pas.
    // Chassis : six couleurs depuis le 20/12/2026 (choix d'Adel pour le
    // Ramadan). Marron, Marron cacahuete, Creme et Gris texture ne sont plus
    // proposes ; le serveur les accepte encore (pages en cache, liens de
    // reprise d'une commande). Les couleurs du motif, elles, restent toutes.
    const FINISHES = {
      'noir':         { label: 'Noir',             hex: '#2A2A2A', color: 0x2A2A2A, roughness: 0.85, metalness: 0.0 },
      'blanc':        { label: 'Blanc',            hex: '#F2F0EB', color: 0xF2F0EB, roughness: 0.85, metalness: 0.0 },
      'gris':         { label: 'Gris',             hex: '#97999B', color: 0x97999B, roughness: 0.85, metalness: 0.0 },
      'marbre':       { label: 'Marbre',           hex: '#E4E2DC', color: 0xE4E2DC, roughness: 0.80, metalness: 0.0 },
      'beige':        { label: 'Beige',            hex: '#D4B996', color: 0xD4B996, roughness: 0.85, metalness: 0.0 },
      'vert-foret':   { label: 'Vert forêt',       hex: '#43523B', color: 0x43523B, roughness: 0.85, metalness: 0.0 }
    };
    const MANDALA_COLORS = {
      'noir':       { label: 'Noir',       hex: '#2A2A2A', color: 0x2A2A2A, roughness: 0.85, metalness: 0.0 },
      'blanc':      { label: 'Blanc',      hex: '#F2F0EB', color: 0xF2F0EB, roughness: 0.85, metalness: 0.0 },
      'rouge':      { label: 'Rouge',      hex: '#B23A3A', color: 0xB23A3A, roughness: 0.85, metalness: 0.0 },
      'rose':       { label: 'Rose',       hex: '#E8308C', color: 0xE8308C, roughness: 0.85, metalness: 0.0 },
      'bleu':       { label: 'Bleu',       hex: '#4A7FC9', color: 0x4A7FC9, roughness: 0.85, metalness: 0.0 },
      'vert-foret': { label: 'Vert forêt', hex: '#43523B', color: 0x43523B, roughness: 0.85, metalness: 0.0 },
      'or':         { label: 'Or',         hex: '#C9A227', color: 0xC9A227, roughness: 0.70, metalness: 0.15 },
      'marron':     { label: 'Marron',     hex: '#927968', color: 0x927968, roughness: 0.85, metalness: 0.0 }
    };

    // Motif photographie sur toutes les photos de coloris : c'est le choix par
    // defaut, pour que la photo affichee soit exactement ce qui est commande.
    const MOTIF_PHOTO = 3;   // confirme par Adel le 06/10/2026
    // Noms des motifs (06/10/2026). Le numero reste la reference de l'atelier
    // (fichiers mandalaN) ; les deux voyagent ensemble jusqu'a la commande Stripe.
    const MOTIF_NOMS = { 1: 'Rosace', 2: 'Lotus', 3: 'Arabesque', 6: 'Ovale', 7: 'Nuage', 8: 'Étoile', 9: 'Arche' };
    // Plaques au prenom (09/12/2026) : motifs 6 a 9, le prenom y est obligatoire.
    // Sans trou : la plaque est collee SUR la tete du bouton (la forme devient le
    // bouton), le centre du prenom sur le centre du bouton (Z 38), a 1 mm de la
    // facade. Fabriquees par outils_production/plaque_prenom/plaque.py, qui fixe
    // aussi la zone du prenom (hauteur h et largeur w maximales, en mm) : la
    // meme ici pour que l'apercu montre la piece imprimee.
    const Z_BOUTON_MM = 38, SAILLIE_MM = 1.0, RELIEF_MM = 1.48;
    const PLAQUES = {
      6: { cle: 'ovale', h: 12, w: 37 },
      7: { cle: 'nuage', h: 10, w: 30 },    // aussi la plaque du modele Nuage
      8: { cle: 'etoile', h: 12, w: 29 },
      9: { cle: 'arche', h: 12, w: 29 }
    };   // inverses le 07/10 a la demande d'Adel : la photo (motif 3) est l'Arabesque
    // Modeles (09/12/2026, choix d'Adel). Prix repris de
    // commande_backend/api/checkout.js (MODELES), qui fait foi. Le Nuage n'a
    // pas de motif de facade : son decor (petits nuages, lune, nuage du
    // bouton) prend la « couleur du motif ». Lanterne et Voute : annoncees.
    // Le prenom, lui, est TOUJOURS dans la couleur du chassis (Adel, 09/12/2026) :
    // il ressort sur la plaque, qui est dans la couleur du motif.
    const MODELES = {
      classique: { nom: 'Classique', prix: 99, note: 'Le modèle de toujours\u00a0: arcades lumineuses et motif en relief sur la façade.' },
      nuage: { nom: 'Nuage', prix: 109, note: 'Un nuage qui s\u2019éclaire en entier, une lune posée dessus et des petits nuages sur la façade. Hauteur 15,5\u00a0cm.' },
      lanterne: { nom: 'Lanterne', bientot: true, note: 'La Lanterne arrive bientôt\u00a0: toit doré ajouré, arcades et médaillon sur la façade. Suivez @adhanbox pour être prévenu.' },
      voute: { nom: 'Voûte étoilée', bientot: true, note: 'La Voûte étoilée arrive bientôt\u00a0: un dôme percé d\u2019étoiles et d\u2019un croissant. Suivez @adhanbox pour être prévenu.' }
    };
    // Option payante : la plaque au prenom, +5 €, comme le serveur. La couleur
    // sur mesure (roue chromatique, +5 €) a ete retiree le 20/12/2026 : le
    // serveur l'accepte encore, cette page ne la propose plus.
    const SUPPLEMENT_EUR = 5;
    // Offres (20/12/2026) : l'AdhanBox seule, ou avec une ou deux lanternes de
    // Ramadan au prenom (20 € piece avec une box au lieu de 24,90 € seule).
    // Cles et prix de commande_backend/lib/offre.js, qui fait foi. Les champs
    // des prenoms et leurs regles sont dans lanterne.js (window.Lanternes).
    const OFFRES = { 'box': 0, 'box-lanterne': 1, 'box-2-lanternes': 2 };   // nombre de lanternes
    const LANTERNE_LOT_EUR = (window.Lanternes && window.Lanternes.PRIX_LOT) || 20;
    // Meme regle que le serveur : lettres latines (accents compris) ou arabes,
    // espace, trait d'union, apostrophe ; 12 caracteres au plus.
    const PRENOM_OK = /^[A-Za-zÀ-ÖØ-öø-ÿŒœ\u0600-\u06FF\u0750-\u077F\uFB50-\uFDFF\uFE70-\uFEFF' -]+$/u;
    const state = {
      offre: 'box',
      modele: 'classique',
      finish: 'noir',
      mandala: MOTIF_PHOTO,
      mandalaColor: 'or',
      prenom: ''
    };
    const nbLanternes = () => OFFRES[state.offre] || 0;
    const teinteChassis = () => FINISHES[state.finish];
    const teinteMotif = () => MANDALA_COLORS[state.mandalaColor];
    const estNuage = () => state.modele === 'nuage';
    const motifVisible = () => estNuage() || state.mandala !== 0;
    const estPlaque = () => !estNuage() && !!PLAQUES[state.mandala];
    // Le prenom n'existe que sur une plaque ou sur le Nuage (sa plaque en nuage).
    const prenomPossible = () => estNuage() || estPlaque();
    const zonePrenom = () => (estNuage() ? PLAQUES[7] : PLAQUES[state.mandala]);
    let nuageGroup = null, nuageCorps = null, nuageDecor = null, nuageDemande = false;
    let calquePlaque = null, calqueNuage = null;   // le prenom dessine en 3D
    let scene, camera, renderer, controls, boxGroup, boxMesh = null, mandalaMesh = null, lidMesh = null;
    let boxSize = null, boxCenter = null;
    let threeStarted = false;
    let rendu3DActif = false;     // la boucle de rendu ne tourne qu'en mode 3D
    let boucleActive = false;
    let mandalaCharge = 0;        // motif deja dans la scene, pour ne pas le recharger

    function makeLoader() {
      const loader = new THREE.GLTFLoader();
      const draco = new THREE.DRACOLoader();
      draco.setDecoderPath('https://www.gstatic.com/draco/versioned/decoders/1.5.6/');
      loader.setDRACOLoader(draco);
      return loader;
    }

    function init3D() {
      if (threeStarted || typeof THREE === 'undefined') return;
      threeStarted = true;

      const container = document.getElementById('canvas3d');
      const width = container.clientWidth || 320;
      const height = container.clientHeight || 320;

      scene = new THREE.Scene();
      camera = new THREE.PerspectiveCamera(38, width / height, 0.01, 10);
      camera.position.set(0.14, 0.11, -0.20);

      renderer = new THREE.WebGLRenderer({ antialias: true, alpha: true });
      renderer.setSize(width, height);
      renderer.setPixelRatio(Math.min(window.devicePixelRatio, 2));
      renderer.toneMapping = THREE.ACESFilmicToneMapping;
      container.appendChild(renderer.domElement);

      controls = new THREE.OrbitControls(camera, renderer.domElement);
      controls.enableDamping = true;
      controls.dampingFactor = 0.05;
      controls.enablePan = false;
      controls.minDistance = 0.10;
      controls.maxDistance = 0.40;
      controls.autoRotate = true;
      controls.autoRotateSpeed = 1.5;
      controls.addEventListener('start', () => { controls.autoRotate = false; });

      // Éclairage doux et enveloppant : les matériaux mats ont besoin de
      // lumière diffuse pour révéler le relief, pas de reflets spéculaires.
      scene.add(new THREE.AmbientLight(0xffffff, 0.55));
      scene.add(new THREE.HemisphereLight(0xfff8ec, 0x8a7a5c, 0.55));
      const key = new THREE.DirectionalLight(0xffffff, 0.95);
      key.position.set(2, 4, 3);
      scene.add(key);
      const fill = new THREE.DirectionalLight(0xfff2dd, 0.45);
      fill.position.set(-2, 2, -3);
      scene.add(fill);

      boxGroup = new THREE.Group();
      scene.add(boxGroup);

      makeLoader().load('adhanbox.glb' + V_MODELES, (gltf) => {
        boxMesh = gltf.scene;
        boxMesh.traverse((child) => {
          if (child.isMesh) child.material = new THREE.MeshStandardMaterial();
        });
        const bounds = new THREE.Box3().setFromObject(boxMesh);
        boxSize = new THREE.Vector3();
        bounds.getSize(boxSize);
        boxCenter = new THREE.Vector3();
        bounds.getCenter(boxCenter);
        boxMesh.position.sub(boxCenter);
        boxGroup.add(boxMesh);
        boxGroup.rotation.x = -Math.PI / 2;
        addGlowAndPort();
        loadLid();
        pret3D();
      }, undefined, (err) => console.error('Erreur de chargement du modèle 3D :', err));

      window.addEventListener('resize', () => {
        const w = container.clientWidth, h = container.clientHeight;
        if (!w || !h) return;    // conteneur masque (mode photo)
        camera.aspect = w / h;
        camera.updateProjectionMatrix();
        renderer.setSize(w, h);
      });
    }

    function animate3D() {
      if (!rendu3DActif) { boucleActive = false; return; }
      boucleActive = true;
      requestAnimationFrame(animate3D);
      controls.update();
      renderer.render(scene, camera);
    }

    // ── Mise en avant du motif ──
    // Au choix d'un motif ou de sa couleur : la caméra glisse face à la
    // façade (face -X monde) et la rotation est verrouillée 3 s, le temps
    // d'apprécier le rendu. Un nouveau choix pendant le verrou relance le
    // compte à rebours.
    let focusTimer = null;
    let focusAnim = null;
    function focusMotifFace() {
      if (!controls || !camera) return;

      controls.autoRotate = false;
      controls.enableRotate = false;
      controls.enableZoom = false;
      // Purge l'inertie d'un drag en cours : sans damping, update() applique
      // le reliquat d'un coup puis le remet à zéro — la caméra ne dérive plus.
      controls.enableDamping = false;
      controls.update();
      if (focusTimer) clearTimeout(focusTimer);
      focusTimer = setTimeout(() => {
        controls.enableRotate = true;
        controls.enableZoom = true;
        controls.enableDamping = true;
        focusTimer = null;
      }, 3000);

      // Même distance qu'actuellement (pas de saut de zoom), légère plongée ;
      // un peu plus de recul pour le Nuage, plus haut (15,5 cm) et plus large.
      const dist = Math.max(camera.position.distanceTo(controls.target), estNuage() ? 0.32 : 0);
      const dir = new THREE.Vector3(-1, 0.28, 0).normalize();
      const from = camera.position.clone();
      const to = controls.target.clone().add(dir.multiplyScalar(dist));

      const start = performance.now();
      if (focusAnim) cancelAnimationFrame(focusAnim);
      const step = (now) => {
        const t = Math.min((now - start) / 800, 1);
        const e = 1 - Math.pow(1 - t, 3); // easeOutCubic
        camera.position.lerpVectors(from, to, e);
        camera.lookAt(controls.target);
        focusAnim = t < 1 ? requestAnimationFrame(step) : null;
      };
      focusAnim = requestAnimationFrame(step);
    }

    // Coque lumineuse uniforme + port USB-C rond — identiques au hero d'accueil.
    // Ces objets ne sont pas affectés par applyFinish (qui ne touche que boxMesh/lidMesh),
    // donc la lueur reste chaude et le port reste noir quelle que soit la couleur choisie.
    function addGlowAndPort() {
      if (!boxSize) return;
      // ── coque lumineuse UNIFORME : même lueur derrière toutes les fenêtres ──
      const glow = new THREE.Mesh(
        new THREE.BoxGeometry(boxSize.x * 0.95, boxSize.y * 0.95, boxSize.z * 1.0),
        new THREE.MeshBasicMaterial({ color: 0xFFEAD0 })
      );
      boxGroup.add(glow);

      // ── port USB-C panneau ROND (press-fit) sur la face opposée au motif (+X) ──
      const usb = new THREE.Group();
      const usbBack = new THREE.Mesh(
        new THREE.CylinderGeometry(0.0100, 0.0100, 0.0020, 36),
        new THREE.MeshStandardMaterial({ color: 0x0c0c0c, roughness: 0.7, metalness: 0.1 })
      );
      usbBack.rotation.z = Math.PI / 2;
      usbBack.position.x = -0.0016;
      usb.add(usbBack);
      const usbBezel = new THREE.Mesh(
        new THREE.CylinderGeometry(0.0083, 0.0083, 0.0040, 36),
        new THREE.MeshStandardMaterial({ color: 0x141414, roughness: 0.5, metalness: 0.2 })
      );
      usbBezel.rotation.z = Math.PI / 2;
      usb.add(usbBezel);
      const usbSlot = new THREE.Mesh(
        new THREE.BoxGeometry(0.0026, 0.0082, 0.0038),
        new THREE.MeshStandardMaterial({ color: 0x050505, roughness: 0.6, metalness: 0.2 })
      );
      usbSlot.position.x = 0.0014;
      usb.add(usbSlot);
      const usbTongue = new THREE.Mesh(
        new THREE.BoxGeometry(0.0018, 0.0060, 0.0014),
        new THREE.MeshStandardMaterial({ color: 0x8c8c8c, roughness: 0.4, metalness: 0.6 })
      );
      usbTongue.position.x = 0.0018;
      usb.add(usbTongue);
      usb.position.set(boxSize.x / 2 - 0.0002, 0, -0.016);
      boxGroup.add(usb);
    }

    function loadLid() {
      makeLoader().load('lid.glb' + V_MODELES, (gltf) => {
        lidMesh = gltf.scene;
        // lid.glb (STL Fusion) est en mm, Z-up jupe vers le bas ; adhanbox.glb est en m → scale 1000×
        lidMesh.scale.setScalar(0.001);
        lidMesh.updateMatrixWorld(true);
        const lidBounds = new THREE.Box3().setFromObject(lidMesh);
        const lidCenter = new THREE.Vector3();
        const lidSize = new THREE.Vector3();
        lidBounds.getCenter(lidCenter);
        lidBounds.getSize(lidSize);
        lidMesh.position.sub(lidCenter);
        if (boxSize) {
          // la jupe de 5 mm s'insère dans l'ouverture de la box
          lidMesh.position.z += boxSize.z / 2 + lidSize.z / 2 - 0.001;
        }
        // Build material with current finish color directly — avoids two-step apply issue
        const f = teinteChassis();
        lidMesh.traverse((child) => {
          if (child.isMesh) {
            // The lid OBJ has no normals → compute them so lighting works
            if (child.geometry && !child.geometry.attributes.normal) {
              child.geometry.computeVertexNormals();
            }
            child.material = new THREE.MeshStandardMaterial({
              color: f.color,
              roughness: f.roughness,
              metalness: f.metalness,
              side: THREE.DoubleSide
            });
          }
        });
        boxGroup.add(lidMesh);
      }, undefined, (err) => console.error('Erreur de chargement du couvercle :', err));
    }

    function applyFinish() {
      const f = teinteChassis();
      [boxMesh, lidMesh, nuageCorps].forEach((mesh) => {
        if (!mesh) return;
        mesh.traverse((child) => {
          if (child.isMesh && !child.userData.texte) {
            child.material.color.setHex(f.color);
            child.material.roughness = f.roughness;
            child.material.metalness = f.metalness;
            child.material.needsUpdate = true;
          }
        });
      });
      majNom3D();                       // le prenom est dans la couleur du chassis
    }

    function applyMandalaColor() {
      const c = teinteMotif();
      [mandalaMesh, nuageDecor].forEach((mesh) => {
        if (!mesh) return;
        mesh.traverse((child) => {
          if (child.isMesh && !child.userData.texte) {
            child.material.color.setHex(c.color);
            child.material.roughness = c.roughness;
            child.material.metalness = c.metalness;
            child.material.needsUpdate = true;
          }
        });
      });
      majNom3D();
    }

    // ─── Le prenom en 3D ───
    // Un calque transparent pose sur la zone du prenom de la plaque. Le
    // navigateur dessine le texte (il lie les lettres arabes) avec la police
    // de l'atelier, Amiri gras, et le meme ajustement que plaque.py : la plus
    // grande taille qui tient dans la zone (h x w mm).
    const PX_MM = 40;
    const POLICE_NOM = 'Amiri, "Times New Roman", serif';
    function mesurerNom(ctx, texte, zone) {
      ctx.font = '700 100px ' + POLICE_NOM;
      const m = ctx.measureText(texte);
      const encreW = m.actualBoundingBoxLeft + m.actualBoundingBoxRight;
      const encreH = m.actualBoundingBoxAscent + m.actualBoundingBoxDescent;
      if (!encreW || !encreH) return null;
      const k = Math.min(zone.h / encreH, zone.w / encreW);   // mm par px de police a 100 px
      return { k: k, hauteur: k * encreH };
    }
    let canvasMesure = null;
    function hauteurLettres() {
      const p = prenomPropre();
      if (!p || !prenomPossible() || !prenomValide()) return 0;
      canvasMesure = canvasMesure || document.createElement('canvas');
      const r = mesurerNom(canvasMesure.getContext('2d'), p, zonePrenom());
      return r ? r.hauteur : 0;
    }
    function creerCalqueNom(zone) {
      const canvas = document.createElement('canvas');
      canvas.width = Math.round(zone.w * PX_MM);
      canvas.height = Math.round(zone.h * PX_MM);
      const tex = new THREE.CanvasTexture(canvas);
      tex.anisotropy = 4;
      const mesh = new THREE.Mesh(
        new THREE.PlaneGeometry(zone.w / 1000, zone.h / 1000),
        new THREE.MeshStandardMaterial({ map: tex, transparent: true, depthWrite: false, roughness: 0.85, metalness: 0.0 })
      );
      // Repere de la coque (comme plaque.py) : facade X = 0, normale -X,
      // droite du spectateur -Y, haut +Z ; juste devant le relief de la plaque,
      // elle-meme collee sur la tete du bouton (1 mm devant la facade).
      const base = new THREE.Matrix4().makeBasis(new THREE.Vector3(0, -1, 0), new THREE.Vector3(0, 0, 1), new THREE.Vector3(-1, 0, 0));
      mesh.quaternion.setFromRotationMatrix(base);
      mesh.position.set(-(SAILLIE_MM + RELIEF_MM + 0.05) / 1000, 0.053, Z_BOUTON_MM / 1000);
      mesh.userData.texte = { canvas: canvas, tex: tex, zone: zone };
      return mesh;
    }
    function dessinerNom(mesh) {
      if (!mesh) return;
      const t = mesh.userData.texte;
      const ctx = t.canvas.getContext('2d');
      ctx.clearRect(0, 0, t.canvas.width, t.canvas.height);
      const p = prenomPossible() && prenomValide() ? prenomPropre() : '';
      const r = p ? mesurerNom(ctx, p, t.zone) : null;
      if (r) {
        ctx.font = '700 ' + (100 * r.k * PX_MM).toFixed(1) + 'px ' + POLICE_NOM;
        const m = ctx.measureText(p);
        const x = t.canvas.width / 2 - (m.actualBoundingBoxRight - m.actualBoundingBoxLeft) / 2;
        const y = t.canvas.height / 2 + (m.actualBoundingBoxAscent - m.actualBoundingBoxDescent) / 2;
        const c = new THREE.Color(teinteChassis().color);                           // couleur de la box
        ctx.fillStyle = '#' + c.clone().multiplyScalar(0.45).getHexString();         // ombre du relief
        ctx.fillText(p, x + 3, y + 3);
        ctx.fillStyle = '#' + c.clone().lerp(new THREE.Color(0xffffff), 0.12).getHexString();
        ctx.fillText(p, x, y);
      }
      t.tex.needsUpdate = true;
    }
    function majNom3D() {
      if (typeof THREE === 'undefined') return;
      dessinerNom(calquePlaque);
      dessinerNom(calqueNuage);
    }
    // La police arrive apres le premier affichage : on redessine quand elle est la.
    function quandPoliceNom(fn) {
      if (document.fonts && document.fonts.load) document.fonts.load('700 100px Amiri', prenomPropre() || 'Adam').then(fn, fn);
      else fn();
    }

    // ─── Plaques au prenom ───
    // plaques/<cle>.glb : la plaque SANS prenom, deja posee sur le bouton dans
    // le repere de la coque (metres), comme adhanbox.glb : on lui applique le
    // meme recentrage que le boitier, sans mise a l'echelle.
    const V_PLAQUES = '?v=2026120903';
    function chargerPlaque(index) {
      const p = PLAQUES[index];
      makeLoader().load('plaques/' + p.cle + '.glb' + V_PLAQUES, (gltf) => {
        if (state.mandala !== index || estNuage()) return;   // choix change pendant le chargement
        const model = gltf.scene;
        model.traverse((c) => {
          if (!c.isMesh) return;
          if (!c.geometry.attributes.normal) c.geometry.computeVertexNormals();
          c.material = new THREE.MeshStandardMaterial({ flatShading: true, side: THREE.DoubleSide });
        });
        const wrapper = new THREE.Group();
        wrapper.add(model);
        calquePlaque = creerCalqueNom(p);
        wrapper.add(calquePlaque);
        wrapper.position.copy(boxCenter).negate();
        if (mandalaMesh) boxGroup.remove(mandalaMesh);
        mandalaMesh = wrapper;
        mandalaCharge = index;
        boxGroup.add(wrapper);
        applyMandalaColor();
        quandPoliceNom(majNom3D);
      }, undefined, (err) => console.error('Erreur de chargement de la plaque :', err));
    }

    // ─── Modele Nuage (09/12/2026) ───
    // nuage.glb : le Nuage assemble, plaque SANS prenom, exporte par
    // export_site.py (hors depot). Mailles : corps
    // (couleur du chassis), decor (couleur du motif), dome (blanc eclaire),
    // diffuseur. Metres, Z en haut, facade en -X : comme adhanbox.glb.
    const V_NUAGE = '?v=2026120902';
    function chargerNuage() {
      if (nuageDemande || !scene) return;
      nuageDemande = true;
      makeLoader().load('nuage.glb' + V_NUAGE, (gltf) => {
        const m = gltf.scene;
        m.traverse((c) => {
          if (!c.isMesh) return;
          if (!c.geometry.attributes.normal) c.geometry.computeVertexNormals();
          const nom = c.name + ' ' + (c.parent ? c.parent.name : '');
          if (/dome/.test(nom)) {
            c.material = new THREE.MeshStandardMaterial({ color: 0xFFF7EA, emissive: 0xFFDDA8, emissiveIntensity: 0.4, roughness: 0.9, metalness: 0.0 });
          } else if (/diffuseur/.test(nom)) {
            c.material = new THREE.MeshBasicMaterial({ color: 0xFFEAD0 });
          } else {
            c.material = new THREE.MeshStandardMaterial({ flatShading: true, side: THREE.DoubleSide });
            if (/decor/.test(nom)) nuageDecor = c; else nuageCorps = c;
          }
        });
        calqueNuage = creerCalqueNom(PLAQUES[7]);
        m.add(calqueNuage);
        const tout = new THREE.Box3().setFromObject(m);
        const centre = new THREE.Vector3();
        tout.getCenter(centre);
        m.position.sub(centre);
        nuageGroup = new THREE.Group();
        nuageGroup.add(m);
        // la meme lueur que la box classique derriere les fenetres en nuage
        if (nuageCorps) {
          const bc = new THREE.Box3().setFromObject(nuageCorps);
          const t = new THREE.Vector3(), c = new THREE.Vector3();
          bc.getSize(t);
          bc.getCenter(c);
          const lueur = new THREE.Mesh(
            new THREE.BoxGeometry(t.x * 0.93, t.y * 0.93, t.z * 0.98),
            new THREE.MeshBasicMaterial({ color: 0xFFEAD0 })
          );
          lueur.position.copy(c.sub(centre));
          nuageGroup.add(lueur);
        }
        nuageGroup.rotation.x = -Math.PI / 2;
        nuageGroup.visible = estNuage();
        scene.add(nuageGroup);
        applyFinish();
        applyMandalaColor();
        quandPoliceNom(majNom3D);
        if (estNuage() && apercu3DPret) focusMotifFace();
      }, undefined, (err) => { nuageDemande = false; console.error('Erreur de chargement du Nuage :', err); });
    }
    function montrerModele3D() {
      if (!boxGroup) return;
      boxGroup.visible = !estNuage();
      if (estNuage()) chargerNuage();
      if (nuageGroup) nuageGroup.visible = estNuage();
    }

    function loadMandala(index) {
      if (mandalaMesh && mandalaCharge === index) { applyMandalaColor(); return; }
      if (mandalaMesh) {
        boxGroup.remove(mandalaMesh);
        mandalaMesh = null;
        mandalaCharge = 0;
      }
      calquePlaque = null;
      if (index === 0 || !boxSize) return;
      if (PLAQUES[index]) { chargerPlaque(index); return; }

      makeLoader().load('mandala' + index + '.glb' + V_MODELES, (gltf) => {
        // L'utilisateur a pu changer de motif pendant le chargement
        if (state.mandala !== index) return;

        const model = gltf.scene;
        model.traverse((child) => {
          if (child.isMesh) child.material = new THREE.MeshStandardMaterial({ side: THREE.DoubleSide });
        });
        const bounds = new THREE.Box3().setFromObject(model);
        const size = new THREE.Vector3();
        bounds.getSize(size);
        const center = new THREE.Vector3();
        bounds.getCenter(center);
        model.position.sub(center);

        const wrapper = new THREE.Group();
        wrapper.add(model);
        // 55 % de la largeur et décalé vers le bas : les fenêtres en arches
        // occupent le haut de la façade (z ≥ 69 mm), le motif doit rester dessous
        const scale = (boxSize.x * 0.55) / Math.max(size.x, size.y, size.z);
        wrapper.scale.setScalar(scale);
        // Façade : face -X locale du boîtier
        wrapper.position.set(-boxSize.x / 2 - 0.0015, 0, -0.008);
        wrapper.rotation.set(0, -Math.PI / 2, 0);

        if (mandalaMesh) boxGroup.remove(mandalaMesh);
        mandalaMesh = wrapper;
        mandalaCharge = index;
        boxGroup.add(mandalaMesh);
        applyMandalaColor();
      }, undefined, (err) => console.error('Erreur de chargement du mandala :', err));
    }

    // ─── Aperçu : la photo réelle d'abord, la 3D à la demande ───
    // three.js et ses chargeurs (~500 Ko) ne sont demandés qu'au clic sur
    // « 3D », ou quand un motif ou une teinte est choisi (la photo ne montre
    // que sa propre configuration). Règle : ce qu'on voit est ce qu'on commande.
    const SCRIPTS_3D = [
      'https://cdnjs.cloudflare.com/ajax/libs/three.js/r128/three.min.js',
      'https://cdn.jsdelivr.net/npm/three@0.128.0/examples/js/controls/OrbitControls.js',
      'https://cdn.jsdelivr.net/npm/three@0.128.0/examples/js/loaders/GLTFLoader.js',
      'https://cdn.jsdelivr.net/npm/three@0.128.0/examples/js/loaders/DRACOLoader.js',
    ];
    // Les modeles ont ete recompresses (Draco) le 06/10/2026 : la version dans
    // l'URL evite qu'un navigateur reserve les anciens fichiers, 30 fois plus gros.
    const V_MODELES = '?v=20261006';
    let chargement3D = null;
    function charger3D() {
      if (chargement3D) return chargement3D;
      const un = (src) => new Promise((ok, ko) => {
        const el = document.createElement('script');
        el.src = src;
        el.onload = ok;
        el.onerror = () => ko(new Error('script 3D : ' + src));
        document.head.appendChild(el);
      });
      // three.min.js d'abord (les trois autres étendent THREE), puis les chargeurs ensemble.
      chargement3D = un(SCRIPTS_3D[0]).then(() => Promise.all(SCRIPTS_3D.slice(1).map(un)));
      chargement3D.catch(() => { chargement3D = null; });   // un échec réseau n'est pas définitif
      return chargement3D;
    }

    const apercuImg = document.getElementById('apercu-photo');
    const apercuLegende = document.getElementById('apercu-legende');
    const canvasBox = document.getElementById('canvas3d');
    const hint3D = document.getElementById('viewport-hint');
    let apercu3DPret = false;

    // La 3D est l'apercu (Adel, 06/10/2026 : les photos reelles sont dans la
    // bande en dessous). La photo du chassis tient lieu d'image d'attente le
    // temps que three.js et le modele arrivent, et reste si la 3D echoue.
    // Ce script est lance apres le premier affichage (chargeur en fin de
    // page) : la photo et le texte n'attendent pas la 3D.
    function montrer3D() {
      apercuLegende.textContent = 'Chargement de l\'aperçu 3D…';
      apercuLegende.hidden = false;
      rendu3DActif = true;
      charger3D().then(() => {
        canvasBox.hidden = false;
        init3D();
        if (boxMesh) pret3D();     // deja initialisee : le modele est la
      }).catch(() => {
        apercuLegende.textContent = estNuage()
          ? 'Aperçu 3D indisponible : voici le Nuage en photo.'
          : 'Aperçu 3D indisponible : voici la photo du châssis choisi.';
      });
    }
    function pret3D() {
      apercu3DPret = true;
      apercuImg.hidden = true;
      apercuLegende.hidden = true;
      hint3D.hidden = false;
      applyFinish();
      loadMandala(state.mandala);
      montrerModele3D();
      if (!boucleActive) animate3D();
      if (motifVisible()) focusMotifFace();   // la face du motif, pas le dos
    }

    // ─── Contrôles du configurateur ───
    function selectIn(group, target) {
      group.forEach((el) => el.classList.remove('active'));
      target.classList.add('active');
    }

    // Génère les pastilles de couleur à partir de la palette partagée
    function buildSwatches(containerId, activeKey, onPick, palette) {
      const container = document.getElementById(containerId);
      const buttons = [];
      Object.entries(palette).forEach(([key, c]) => {
        const btn = document.createElement('button');
        btn.className = 'swatch' + (key === activeKey ? ' active' : '');
        btn.style.background = c.hex;
        btn.title = c.label;
        btn.setAttribute('aria-label', c.label);
        btn.dataset.key = key;
        btn.addEventListener('click', () => {
          selectIn(buttons, btn);
          onPick(key);
          updateQuoteLink();
        });
        container.appendChild(btn);
        buttons.push(btn);
      });
      return buttons;
    }

    const finishBtns = buildSwatches('finish-swatches', state.finish, (key) => {
      state.finish = key;
      document.getElementById('finish-note').textContent = FINISHES[key].label + ' — finition mate.';
      applyFinish();
      montrerColoris(key);
      if (!apercu3DPret) {               // en attendant la 3D, l'image d'attente suit le chassis
        const ph = photoDe(key);
        if (ph) { apercuImg.src = ph.src; apercuImg.alt = ph.alt; }
      }
    }, FINISHES);

    const mcolorBtns = buildSwatches('mcolor-swatches', state.mandalaColor, (key) => {
      state.mandalaColor = key;
      majNoteMotif();
      applyMandalaColor();
      if (apercu3DPret && motifVisible()) focusMotifFace();
    }, MANDALA_COLORS);
    function majNoteMotif() {
      const note = document.getElementById('mcolor-note');
      note.textContent = estNuage() ? 'Nuage du bouton, petits nuages et lune.' : '';
      note.hidden = !note.textContent;
    }

    // ─── Offre : AdhanBox seule, ou avec une ou deux lanternes au prenom ───
    const offreBtns = document.querySelectorAll('[data-offre]');
    const lanternesGroupe = document.getElementById('lanternes-group');
    const lanternes = (window.Lanternes && document.getElementById('lanternes-champs'))
      ? window.Lanternes.monter(document.getElementById('lanternes-champs'), () => updateQuoteLink())
      : null;
    function choisirOffre(cle) {
      if (!(cle in OFFRES) || (OFFRES[cle] && !lanternes)) cle = 'box';   // lanterne.js absent : la box seule
      state.offre = cle;
      const n = nbLanternes();
      offreBtns.forEach((b) => {
        b.classList.toggle('active', b.dataset.offre === cle);
        b.setAttribute('aria-pressed', b.dataset.offre === cle ? 'true' : 'false');
      });
      if (lanternes) lanternes.regler(n);
      if (lanternesGroupe) {
        lanternesGroupe.hidden = !n;
        const titre = document.getElementById('lanternes-titre');
        if (titre) titre.textContent = n > 1 ? 'Vos 2 lanternes de Ramadan' : 'Votre lanterne de Ramadan';
        const note = document.getElementById('lanternes-note');
        if (note) note.textContent = (n > 1 ? 'Noires, fabriquées à la commande : avec elles' : 'Noire, fabriquée à la commande : avec elle') +
          ', votre colis part sous 5 à 7 jours ouvrés. ' +
          (n > 1 ? 'Personnalisées à vos prénoms, elles ne sont ni reprises ni échangées' : 'Personnalisée à votre prénom, elle n’est ni reprise ni échangée') +
          ', sauf défaut.';
      }
      updateQuoteLink();
    }
    offreBtns.forEach((b) => b.addEventListener('click', () => choisirOffre(b.dataset.offre)));

    // ─── Modele ───
    const modeleBtns = document.querySelectorAll('[data-modele]');
    modeleBtns.forEach((btn) => btn.addEventListener('click', () => {
      const m = MODELES[btn.dataset.modele];
      document.getElementById('modele-note').textContent = m.note;
      if (m.bientot) return;            // annonce : on ne change pas la selection
      state.modele = btn.dataset.modele;
      modeleBtns.forEach((b) => {
        b.classList.toggle('active', b === btn);
        b.setAttribute('aria-pressed', b === btn ? 'true' : 'false');
      });
      majModele();
    }));
    function majModele() {
      const n = estNuage();
      document.getElementById('motif-group').hidden = n;
      document.getElementById('mcolor-label').textContent = n ? 'Couleur du décor' : 'Couleur du motif';
      document.getElementById('mandala-color-group').style.display = motifVisible() ? 'block' : 'none';
      majNoteMotif();
      majPrenomGroupe();
      if (!apercu3DPret) {             // image d'attente de la 3D
        const ph = n ? { src: 'modeles/nuage.jpg', alt: 'AdhanBox Nuage, allumée' } : photoDe(state.finish);
        if (ph) { apercuImg.src = ph.src; apercuImg.alt = ph.alt; }
      }
      montrerModele3D();
      if (apercu3DPret) focusMotifFace();
      updateQuoteLink();
    }

    // ─── Prenom : sur une plaque (obligatoire) ou sur le Nuage (facultatif) ───
    const champPrenom = document.getElementById('prenom');
    const notePrenom = document.getElementById('prenom-note');
    const prenomPropre = () => state.prenom.normalize('NFC').replace(/[\u2019`]/g, "'").replace(/\s+/g, ' ').trim();
    const prenomValide = () => { const p = prenomPropre(); return !p || ([...p].length <= 12 && PRENOM_OK.test(p)); };
    function notePrenomBase() {
      return estNuage()
        ? 'Facultatif\u00a0: le prénom en relief sur le nuage du bouton, dans la couleur du châssis, en lettres latines ou arabes (12 caractères au plus).'
        : 'En relief sur la plaque, dans la couleur du châssis, en lettres latines ou arabes (12 caractères au plus).';
    }
    // strict : au moment de commander, un prenom manquant sur une plaque est
    // signale ; pendant la saisie, on ne gronde pas un champ encore vide.
    function verifierPrenom(strict) {
      if (!prenomPossible()) return true;          // champ cache : rien a verifier, rien d'envoye
      const valide = prenomValide();
      const manquant = estPlaque() && !prenomPropre();
      const erreur = !valide || (strict && manquant);
      champPrenom.classList.toggle('invalide', erreur);
      champPrenom.setAttribute('aria-invalid', erreur ? 'true' : 'false');
      notePrenom.classList.toggle('erreur', erreur);
      let note = notePrenomBase();
      if (!valide) {
        note = 'Lettres latines ou arabes seulement (espace, trait d\u2019union et apostrophe acceptés), 12 caractères au plus.';
      } else if (strict && manquant) {
        note = 'Écrivez le prénom à mettre sur la plaque, ou choisissez un autre motif.';
      } else {
        const h = hauteurLettres();
        if (h && h < 5) {
          note = 'Prénom long\u00a0: les lettres feront environ ' + h.toFixed(1).replace('.', ',') + '\u00a0mm de haut' +
            (estPlaque() && state.mandala !== 6 ? '. L\u2019Ovale, plus large, leur laisse un peu plus de place.' : '.');
        }
      }
      notePrenom.textContent = note;
      return valide && !manquant;
    }
    function majPrenomGroupe() {
      document.getElementById('prenom-group').hidden = !prenomPossible();
      document.getElementById('prenom-titre').textContent = estNuage() ? 'Prénom sur le nuage' : 'Prénom sur la plaque';
      champPrenom.placeholder = estNuage() ? 'Facultatif — Adam, Maryam, آدم…' : 'Adam, Maryam, آدم…';
      champPrenom.required = estPlaque();
      verifierPrenom(false);
      majNom3D();
    }
    champPrenom.addEventListener('input', () => {
      state.prenom = champPrenom.value;
      verifierPrenom(false);
      updateQuoteLink();
      quandPoliceNom(majNom3D);
    });
    // Un prenom deja tape (retour arriere, rechargement) compte tout de suite.
    state.prenom = champPrenom.value;
    majPrenomGroupe();
    quandPoliceNom(() => verifierPrenom(false));   // mesures justes une fois la police la

    const mandalaBtns = document.querySelectorAll('[data-mandala]');
    mandalaBtns.forEach((btn) => {
      btn.addEventListener('click', () => {
        state.mandala = parseInt(btn.dataset.mandala, 10);
        selectIn(mandalaBtns, btn);
        document.getElementById('mandala-color-group').style.display = motifVisible() ? 'block' : 'none';
        majPrenomGroupe();
        updateQuoteLink();
        if (apercu3DPret) {            // sinon pret3D() chargera le motif de l'etat
          loadMandala(state.mandala);
          if (state.mandala !== 0) focusMotifFace();
        }
      });
    });

    // Photo du chassis dans la bande des coloris (image d'attente de la 3D).
    function photoDe(finish) {
      const fig = colorisVues.find((f) => f.dataset.finish === finish);
      if (!fig) return null;
      const img = fig.querySelector('img');
      const m = (img.getAttribute('src') || '').match(/--([a-z-]+)\.jpg$/);
      // La bande affiche la vignette (coloris/mini/) ; l'apercu veut la grande photo.
      return { src: img.getAttribute('src').replace('coloris/mini/', 'coloris/'), couleur: m ? m[1] : null, alt: img.alt };
    }

    // ─── Coloris en photo ───
    // La bande de photos au-dessus du configurateur (liste ecrite par
    // outils_production/maj_coloris.py) suit la pastille du chassis : la photo
    // du coloris choisi est entouree et ramenee dans la bande. Les couleurs du
    // site sans photo sont nommees dessous plutot que passees sous silence ;
    // elles se deduisent de FINISHES, il n'y a rien a tenir a jour ici.
    const coloris = document.querySelector('[data-coloris]');
    const colorisPiste = coloris ? coloris.querySelector('.coloris-piste') : null;
    const colorisVues = colorisPiste ? Array.from(colorisPiste.querySelectorAll('figure[data-finish]')) : [];
    const colorisDoux = !(window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches);

    function montrerColoris(key) {
      if (!colorisPiste) return;
      coloris.querySelectorAll('[data-finish]').forEach((el) => el.classList.toggle('choisi', el.dataset.finish === key));
      const vue = colorisVues.find((f) => f.dataset.finish === key);
      if (!vue) return;
      // Deja entierement a l'ecran : on ne fait rien bouger.
      const g = vue.offsetLeft, d = g + vue.offsetWidth;
      if (g >= colorisPiste.scrollLeft && d <= colorisPiste.scrollLeft + colorisPiste.clientWidth) return;
      colorisPiste.scrollTo({ left: g - (colorisPiste.clientWidth - vue.offsetWidth) / 2, behavior: colorisDoux ? 'smooth' : 'auto' });
    }

    if (colorisPiste) {
      const prec = coloris.querySelector('.coloris-prec');
      const suiv = coloris.querySelector('.coloris-suiv');
      const pas = (sens) => colorisPiste.scrollBy({ left: sens * colorisPiste.clientWidth * 0.75, behavior: colorisDoux ? 'smooth' : 'auto' });
      prec.addEventListener('click', () => pas(-1));
      suiv.addEventListener('click', () => pas(1));
      let attente = 0;
      const peindre = () => {
        attente = 0;
        const max = colorisPiste.scrollWidth - colorisPiste.clientWidth;
        prec.hidden = suiv.hidden = max <= 2;   // tout tient a l'ecran : pas de fleches
        prec.disabled = colorisPiste.scrollLeft <= 2;
        suiv.disabled = colorisPiste.scrollLeft >= max - 2;
      };
      const plusTard = () => { if (!attente) attente = requestAnimationFrame(peindre); };
      colorisPiste.addEventListener('scroll', plusTard, { passive: true });
      window.addEventListener('resize', plusTard);
      peindre();

      colorisVues.forEach((fig) => {
        fig.style.cursor = 'pointer';
        fig.addEventListener('click', () => {
          const btn = finishBtns.find((b) => b.dataset.key === fig.dataset.finish);
          if (btn) btn.click();
        });
      });

      const photographies = new Set(colorisVues.map((f) => f.dataset.finish));
      const sansPhoto = Object.keys(FINISHES).filter((k) => !photographies.has(k));
      const ligne = document.getElementById('coloris-sans-photo');
      if (ligne && sansPhoto.length) {
        ligne.append(' Aussi en ');
        sansPhoto.forEach((k, i) => {
          if (i) ligne.append(i === sansPhoto.length - 1 ? ' et ' : ', ');
          const nom = document.createElement('span');
          nom.dataset.finish = k;
          const pastille = document.createElement('span');
          pastille.className = 'pastille';
          pastille.setAttribute('aria-hidden', 'true');
          pastille.style.background = FINISHES[k].hex;
          nom.append(pastille, FINISHES[k].label);
          ligne.append(nom);
        });
        ligne.append(' — pas encore en photo, l’aperçu 3D ci-dessous vous en montre la teinte.');
      }
    }

    // ─── Commande : le bouton crée la commande via le backend
    //     (config transmise UNE fois, visible dans Stripe + email de
    //     confirmation personnalisé). Si le backend est indisponible,
    //     secours automatique : Payment Link direct (client_reference_id).
    const CHECKOUT_BACKEND = 'https://adhanbox-commande.vercel.app';
    const STRIPE_PAYMENT_LINK = 'https://buy.stripe.com/00w00kg6P7sb5Woe7LfjG01';
    // Prix : MODELES (99 € le Classique depuis le 2 novembre 2026, 109 € le
    // Nuage), les memes que commande_backend/api/checkout.js, qui fait foi.
    const DOMICILE_EUR = 5;

    // ─── Livraison : point relais (offert) ou domicile (+5 €) ───
    // Le point relais lui-meme se choisit APRES le paiement (merci.html +
    // api/relais.js) : le bouton de commande n'est plus jamais grise. Ici on
    // ne garde que le choix du mode, et une sonde du backend (/api/map-token)
    // qui cache l'option relais si Boxtal est indisponible.
    const deliv = { mode: 'relais', enabled: null };
    const $ = (id) => document.getElementById(id);
    const delivBtns = document.querySelectorAll('[data-livraison]');

    function setDeliveryMode(mode) {
      deliv.mode = mode;
      delivBtns.forEach((b) => b.classList.toggle('active', b.dataset.livraison === mode));
      $('relais-note').hidden = mode !== 'relais';
      $('domicile-note').hidden = mode !== 'domicile';
      updateQuoteLink();
    }
    delivBtns.forEach((b) => b.addEventListener('click', () => setDeliveryMode(b.dataset.livraison)));

    function disableRelais(reason) {
      deliv.enabled = false;
      $('deliv-relais').hidden = true;
      setDeliveryMode('domicile');
      if (reason) console.warn('Point relais désactivé :', reason);
    }
    fetch(CHECKOUT_BACKEND + '/api/map-token')
      .then((r) => r.json())
      .then((d) => { if (!d || !d.enabled) throw new Error((d && d.error) || 'relais indisponible'); deliv.enabled = true; })
      .catch((err) => disableRelais(err && err.message));
    function slug(s) {
      return (s || '').toLowerCase()
        .normalize('NFD').replace(/[̀-ͯ]/g, '')
        .replace(/[^a-z0-9]+/g, '-').replace(/^-+|-+$/g, '').slice(0, 40);
    }
    // Prix de la configuration : le modele, puis +5 € par option payante.
    // Meme calcul que commande_backend/api/checkout.js, qui fait foi.
    function prixConfig() {
      const options = [];
      // Plaque : le prenom y est obligatoire, le supplement compte des le choix.
      const p = prenomValide() ? prenomPropre() : '';
      const nom = p ? ' «\u00a0' + p + '\u00a0»' : '';
      if (estPlaque()) options.push('plaque au prénom' + nom);
      else if (estNuage() && p) options.push('prénom' + nom);
      const base = MODELES[state.modele].prix;
      const nL = nbLanternes();
      return { base: base, options: options, lanternes: nL,
               total: base + SUPPLEMENT_EUR * options.length + LANTERNE_LOT_EUR * nL };
    }
    const euros = (n) => (Number.isInteger(n) ? String(n) : n.toFixed(2).replace('.', ',')) + '\u00a0€';
    // Le lien Stripe de secours est a 99 € : il ne sert que pour la
    // configuration de base (AdhanBox seule, Classique, sans plaque au prenom).
    const secoursPossible = () => state.offre === 'box' && state.modele === 'classique' && !prixConfig().options.length;

    function updateQuoteLink() {
      const finish = teinteChassis().label;
      // référence lisible pour Stripe : chassis + motif (+ teinte)
      let ref = (estNuage() ? 'nuage_' : '') + 'chassis-' + slug(finish);
      if (!motifVisible()) {
        ref += '_sans-motif';
      } else {
        ref += (estNuage() ? '_decor-' : '_motif-' + state.mandala + '-') + slug(teinteMotif().label);
      }
      const prix = prixConfig();
      const cta = document.getElementById('config-cta');
      cta.href = secoursPossible() ? STRIPE_PAYMENT_LINK + '?client_reference_id=' + encodeURIComponent(ref) : '#commande';
      const total = prix.total + (deliv.mode === 'domicile' ? DOMICILE_EUR : 0);
      cta.textContent = 'Commander cette configuration — ' + euros(total);
      const note = document.getElementById('cta-note');
      if (note) note.textContent = 'Paiement sécurisé par Stripe · 3× sans frais possible · ' +
        (deliv.mode === 'domicile' ? 'livraison à domicile 5 €.' : 'point relais offert.');
      // Recapitulatif des supplements au-dessus du bouton
      const recap = document.getElementById('recap');
      if (recap) {
        recap.hidden = !prix.options.length && !prix.lanternes;
        recap.textContent = 'AdhanBox ' + euros(prix.base) +
          prix.options.map((o) => ' + ' + o + ' ' + euros(SUPPLEMENT_EUR)).join('') +
          (prix.lanternes ? ' + ' + (prix.lanternes > 1 ? prix.lanternes + ' lanternes' : 'lanterne') + ' au prénom ' +
            euros(LANTERNE_LOT_EUR * prix.lanternes) : '');
      }
      // Barre d'achat (mobile)
      const bp = document.getElementById('barre-prix'), bd = document.getElementById('barre-detail');
      if (bp) bp.textContent = euros(prix.total);
      if (bd) bd.textContent = 'ou 3 × ' + euros(Math.round(prix.total / 3 * 100) / 100) + ' · ' +
        (deliv.mode === 'domicile' ? 'livraison 5 €' : 'point relais offert');
    }
    updateQuoteLink();
    // Offre demandee par le lien (accueil, page lanterne) : ?offre=box-lanterne
    try { choisirOffre(new URLSearchParams(location.search).get('offre') || 'box'); } catch (e) { choisirOffre('box'); }

    montrer3D();

    // Note et nombre d'avis sous le bouton, depuis le backend (cache CDN 5 min).
    fetch(CHECKOUT_BACKEND + '/api/reviews')
      .then((r) => r.json())
      .then((d) => {
        if (!d || !d.count) return;
        const note = document.getElementById('note-moyenne'), nb = document.getElementById('nb-avis');
        if (note && d.average) note.textContent = String(Math.round(d.average * 10) / 10).replace('.', ',') + '/5';
        if (nb) nb.textContent = d.count + ' avis';
      })
      .catch(() => {});

    // Barre d'achat fixe (mobile) : masquee des que le vrai bouton de
    // commande est a l'ecran, pour ne pas le doubler.
    const barreAchat = document.getElementById('barre-achat');
    if (barreAchat && 'IntersectionObserver' in window) {
      new IntersectionObserver((entries) => {
        barreAchat.classList.toggle('cachee', entries[0].isIntersecting);
      }, { threshold: 0.3 }).observe(document.getElementById('config-cta'));
    }

    // Paiement via le backend : on intercepte le clic, on crée la session
    // Checkout (config incluse) puis on redirige. En cas d'échec (backend
    // down, réseau), on laisse suivre le lien Stripe de secours (cta.href).
    document.getElementById('config-cta').addEventListener('click', function (e) {
      const cta = e.currentTarget;
      if (!verifierPrenom(true)) {      // le serveur le refuserait : on le dit ici
        e.preventDefault();
        champPrenom.focus();
        return;
      }
      const nL = nbLanternes();
      if (nL) {                         // un prenom par lanterne, sinon rien ne part
        const v = lanternes.verifier(true);
        if (!v.ok) { e.preventDefault(); v.champ.focus(); return; }
      }
      if (!CHECKOUT_BACKEND || (cta.dataset.busy && secoursPossible())) return; // secours : lien direct
      e.preventDefault();
      if (cta.dataset.busy) return;
      cta.dataset.busy = '1';
      const prevText = cta.textContent;
      cta.textContent = 'Ouverture du paiement sécurisé…';
      fetch(CHECKOUT_BACKEND + '/api/checkout', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({
          // offre et lanternes ne partent qu'avec une lanterne : pour une
          // AdhanBox seule, la demande est exactement celle d'avant.
          offre: nL ? state.offre : undefined,
          lanternes: nL ? lanternes.lire() : undefined,
          modele: state.modele,
          finish: state.finish,
          mandala: state.mandala,
          mandalaColor: state.mandalaColor,
          prenom: prenomPossible() ? (prenomPropre() || undefined) : undefined,
          livraison: deliv.enabled === false ? 'domicile' : deliv.mode,
          relais: null   // choisi apres le paiement (merci.html)
        })
      })
        .then(function (r) { return r.json(); })
        .then(function (d) {
          // Le serveur renvoie l'offre qu'il a comprise. Un serveur qui ne
          // connaitrait pas les lanternes ferait payer une AdhanBox seule :
          // dans ce cas on n'ouvre PAS le paiement.
          if (d && d.url && nL && d.offre !== state.offre) throw new Error('offre non reconnue');
          if (d && d.url) { window.location.href = d.url; }
          else { throw new Error((d && d.error) || 'réponse invalide'); }
        })
        .catch(function () {
          delete cta.dataset.busy;
          cta.textContent = prevText;
          // Secours : Payment Link direct (la config passe en client_reference_id),
          // seulement pour la configuration de base : il est a 99 €.
          if (secoursPossible()) { window.location.href = cta.href; return; }
          const note = document.getElementById('cta-note');
          if (note) note.textContent = 'Le paiement n\u2019a pas pu s\u2019ouvrir. Réessayez dans un instant ; si cela persiste, écrivez-nous à contact@adhanbox.fr.';
        });
    });

    // Retour depuis la page Stripe (29/10/2026) : le navigateur restaure la
    // page telle quelle (bfcache), bouton encore marque « busy ». Le clic
    // suivant partait alors sur le Payment Link de secours : ni couleur, ni
    // point relais, ni frais de port, retour sur stripe.com. On le libere.
    window.addEventListener('pageshow', function (e) {
      if (!e.persisted) return;
      delete document.getElementById('config-cta').dataset.busy;
      updateQuoteLink();
    });
