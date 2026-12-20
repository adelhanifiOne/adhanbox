/* ════════════════════════════════════════════════════════════
   Lanterne de Ramadan au prénom — prix, règles des prénoms et champs de
   saisie, partagés par personnaliser.html (lots avec une AdhanBox) et
   lanterne.html (la lanterne seule).

   Les prix et les règles sont ceux de commande_backend/lib/offre.js, qui
   fait foi : le serveur refuse ce que cette page laisserait passer.
   La lanterne n'existe qu'en noir ; chacune porte un prénom, en lettres
   latines (obligatoire) et en arabe (facultatif : sans lui, l'écriture est
   proposée au client, qui la valide avant l'impression).
   ════════════════════════════════════════════════════════════ */
(function () {
  var PRIX_SEULE = 24.9;   // la lanterne commandée seule
  var PRIX_LOT = 20;       // la même, avec une AdhanBox
  var MAX = 4;             // lanternes seules par commande
  var LONGUEUR = 20;       // caractères par écriture
  var LATIN = /^[A-Za-zÀ-ÖØ-öø-ÿŒœ' -]+$/;
  var ARABE = /^[\u0600-\u06FF\u0750-\u077F\uFB50-\uFDFF\uFE70-\uFEFF ]+$/;
  var EXEMPLES = [['Yasmine', 'ياسمين'], ['Ilyès', 'إلياس'], ['Sara', 'سارة'], ['Youssef', 'يوسف']];

  function propre(v) {
    return String(v == null ? '' : v).normalize('NFC').replace(/[\u2019`]/g, "'").replace(/\s+/g, ' ').trim();
  }
  function longueur(t) { return Array.from(t).length; }
  function euros(n) { return (Math.round(n) === n ? String(n) : n.toFixed(2).replace('.', ',')) + '\u00a0€'; }

  /**
   * Pose les champs des prénoms dans `conteneur`.
   * @param {Function} surChangement appelée à chaque frappe et à chaque changement de nombre
   * @returns {{regler:Function, lire:Function, verifier:Function}}
   */
  function monter(conteneur, surChangement) {
    var valeurs = [];     // ce qui a été tapé, gardé quand le nombre de lanternes change
    var fiches = [];

    function fiche(i) {
      var el = document.createElement('div');
      el.className = 'lanterne-fiche';
      var idP = 'lanterne-prenom-' + (i + 1), idA = 'lanterne-arabe-' + (i + 1), idN = 'lanterne-note-' + (i + 1);
      el.innerHTML =
        '<p class="lanterne-rang">Lanterne ' + (i + 1) + '</p>' +
        '<div class="lanterne-champs">' +
          '<label for="' + idP + '"><span>Prénom</span>' +
            '<input type="text" id="' + idP + '" class="prenom-champ" maxlength="' + LONGUEUR + '" autocomplete="off" spellcheck="false" autocapitalize="words" placeholder="' + EXEMPLES[i % EXEMPLES.length][0] + '" aria-describedby="' + idN + '"></label>' +
          '<label for="' + idA + '"><span>En arabe <i>facultatif</i></span>' +
            '<input type="text" id="' + idA + '" class="prenom-champ" maxlength="' + LONGUEUR + '" dir="rtl" lang="ar" autocomplete="off" spellcheck="false" placeholder="' + EXEMPLES[i % EXEMPLES.length][1] + '" aria-describedby="' + idN + '"></label>' +
        '</div>' +
        '<p class="control-note lanterne-note" id="' + idN + '"></p>';
      var f = { el: el, prenom: el.querySelector('#' + idP), arabe: el.querySelector('#' + idA), note: el.querySelector('#' + idN) };
      var v = valeurs[i] || (valeurs[i] = { prenom: '', arabe: '' });
      f.prenom.value = v.prenom; f.arabe.value = v.arabe;
      [f.prenom, f.arabe].forEach(function (champ) {
        champ.addEventListener('input', function () {
          v.prenom = f.prenom.value; v.arabe = f.arabe.value;
          controler(f, false);
          if (surChangement) surChangement();
        });
      });
      return f;
    }

    // strict : au moment de commander, un prénom manquant est signalé ;
    // pendant la saisie, on ne gronde pas un champ encore vide.
    function controler(f, strict) {
      var p = propre(f.prenom.value), a = propre(f.arabe.value);
      var pMauvais = !!p && (longueur(p) > LONGUEUR || !LATIN.test(p));
      var pManque = !p;
      var aMauvais = !!a && (longueur(a) > LONGUEUR || !ARABE.test(a));
      var errP = pMauvais || (strict && pManque);
      f.prenom.classList.toggle('invalide', errP);
      f.prenom.setAttribute('aria-invalid', errP ? 'true' : 'false');
      f.arabe.classList.toggle('invalide', aMauvais);
      f.arabe.setAttribute('aria-invalid', aMauvais ? 'true' : 'false');
      var note = a
        ? 'Le prénom sera écrit en arabe au-dessus, en français dessous.'
        : 'Sans l\u2019écriture arabe, nous vous la proposons par e-mail et attendons votre accord avant d\u2019imprimer.';
      if (pMauvais) note = 'Prénom\u00a0: lettres latines seulement (espace, trait d\u2019union et apostrophe acceptés), ' + LONGUEUR + ' caractères au plus.';
      else if (aMauvais) note = 'En arabe\u00a0: lettres arabes seulement, ' + LONGUEUR + ' caractères au plus. Ou laissez vide, nous vous proposerons l\u2019écriture.';
      else if (strict && pManque) note = 'Écrivez le prénom à mettre sur la lanterne.';
      f.note.textContent = note;
      f.note.classList.toggle('erreur', errP || aMauvais);
      return { ok: !pMauvais && !pManque && !aMauvais, champ: (pMauvais || pManque) ? f.prenom : f.arabe };
    }

    return {
      /** Affiche n fiches (0 = aucune). */
      regler: function (n) {
        conteneur.textContent = '';
        fiches = [];
        for (var i = 0; i < n; i++) {
          var f = fiche(i);
          fiches.push(f);
          conteneur.appendChild(f.el);
          controler(f, false);
        }
        conteneur.classList.toggle('plusieurs', n > 1);
      },
      /** [{ prenom, arabe }] nettoyés, comme le serveur les attend. */
      lire: function () {
        return fiches.map(function (f) { return { prenom: propre(f.prenom.value), arabe: propre(f.arabe.value) }; });
      },
      /** { ok, champ } : champ = le premier champ à corriger. */
      verifier: function (strict) {
        var premier = null;
        fiches.forEach(function (f) {
          var r = controler(f, strict);
          if (!r.ok && !premier) premier = r.champ;
        });
        return { ok: !premier, champ: premier };
      }
    };
  }

  window.Lanternes = { PRIX_SEULE: PRIX_SEULE, PRIX_LOT: PRIX_LOT, MAX: MAX, monter: monter, euros: euros };
})();
