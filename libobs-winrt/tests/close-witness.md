# Observation du drainage WGC sous Windows

Ce diagnostic couvre les retraits de captures de fenêtres FreeThreaded. Chaque retrait conserve ses jalons dans un emplacement préalloué. Par défaut, le journal détaillé reste silencieux si le drainage revient avant l'alerte. Pour l'obtenir aussi en cas de succès rapide, définir `VOIDGLASS_WGC_CLOSE_WITNESS=1` dans l’environnement hérité par le Recorder avant le démarrage du thread vidéo. Laisser `VG_WGC_FORCE_LEGACY` désactivé.

Le [laboratoire de fermeture](close-lab.md) ajoute une reproduction CPU à deux retraits et une pause facultative sur un ticket précis. Pour une observation sans pause, laisser `VOIDGLASS_WGC_CLOSE_DELAY_TICKET` non défini. Dans la construction de diagnostic, `origin` indique le chemin de retrait et `drainQpc` le début du drainage. Une ligne distincte `[VGWGC.drain] phase=collected` suit la collecte sur le dispatcher.

## Lecture du journal natif

Rechercher `[VGWGC.close]`. Au seuil d’attente existant de cinq secondes, `closingTicket` identifie le retrait en cours sous le verrou de file (zéro si aucun). Les jalons sont lus ensuite, hors verrou (`phase=waiting`). Le worker a pu avancer entre ces deux lectures. Une autre photographie suit le retour du join (`phase=joined`), avant la collecte finale des références sur le dispatcher. Le délai et l’obligation de joindre le worker restent inchangés.

Lors d'une perte détectée par `wc_tick`, le transfert des ressources au slot est immédiat. La file publie ce travail au tick suivant, après le passage normal des messages de la boucle graphique. À l'arrêt, la jointure publie aussi les derniers retraits différés sans exiger de nouveau tick. La différence `worker − retire` inclut cet intervalle et le temps passé derrière un éventuel retrait précédent. Le test CPU `LostWindowHandoff` vérifie la propriété du slot, la réouverture et les deux chemins de publication.

- Chaque photographie contient au plus 32 lignes. Chaque emplacement conserve le dernier ticket retiré depuis le démarrage du thread vidéo. Un nouveau retrait sur cet emplacement écrase la trace précédente. Corréler par ticket dans la même file. La génération est locale à la capture.
- `retire` précède la mise en file. `worker` marque la prise en charge. `pool.close` et `session.close` précèdent les appels correspondants. Leur marqueur `.release` suit le retour de Close ou le traitement de son exception et précède la destruction de la référence locale. Une ressource absente peut ne produire aucune de ces deux marques.
- De `device.release` à `access.release`, chaque marque précède la remise à zéro du membre, même s’il est vide. `references.released` suit la dernière affectation, avant la restitution de l’emplacement. La libération du `GraphicsCaptureItem` reste sur le dispatcher, hors de cette trace.
- `last` indique la dernière étape atteinte lors de la lecture. Les horodatages sont des ticks QPC. Pour deux valeurs présentes et une fréquence positive, diviser leur différence par `frequency` pour obtenir les secondes. `sampleQpc` est relevé juste après la lecture. Une lecture concurrente instable donne `snapshot=changing` sans nouvelle tentative.

Les marqueurs utilisent des atomiques sans verrou, sans allocation ni nouvelle journalisation sur le worker. L’émission des lignes réutilise le journal OBS, hors du verrou de file. Elle peut modifier légèrement la chronologie. Un arrêt brutal ou l’indisponibilité du journal peuvent empêcher la restitution. Une étape isolée ne prouve ni le point de blocage exact dans Windows, ni la destruction définitive d’un objet COM. Conserver le verdict du superviseur et les compteurs de drainage.

## Vérification CPU seule

Depuis la racine du fork, dans un environnement MSVC x64 avec le dossier `build_wgc_cpu` créé au préalable, exécuter les deux commandes suivantes.

```powershell
cl.exe /nologo /std:c++17 /EHsc /utf-8 /O2 /W4 /WX /DNDEBUG /Fobuild_wgc_cpu/owned-close-queue-tests.obj /Febuild_wgc_cpu/owned-close-queue-tests.exe libobs-winrt/tests/owned-close-queue-tests.cpp
./build_wgc_cpu/owned-close-queue-tests.exe
```

Sur la version initiale de la sonde, MSVC 14.52.37025 et SDK 10.0.22621.0 ont donné 78 contrôles réussis, avec 12 répétitions réussies. Les blocages, exceptions et références sont simulés. Le fichier `winrt-capture.cpp` a aussi compilé en objet isolé avec les en-têtes générés et `/D_SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS` pour le SDK en C++17. Cette vérification exclut l’édition de liens et les prises matérielles.
