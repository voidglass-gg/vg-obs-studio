# Diagnostic de la fermeture WGC avec deux retraits

**Le compteur `live=0 pending=1 closing=1` est reproductible avec plusieurs causes distinctes.** Il établit que deux retraits occupent la file. Un seul utilise le worker. Le second attend sa prise en charge. Ces compteurs ne désignent ni la dernière session retirée ni l’appel Windows concerné.

## Point de départ

Les empreintes des deux journaux natifs ont été revérifiées contre `REWORK/qualification-2026-12-15/close.json` de VoidGlass-Obs au commit `c699ccb`. Les temps de ce tableau proviennent du journal du Recorder, en millisecondes après la réception de STOP.

| Prise | Sortie du helper, code 0 | Canvas libéré | Alerte de drainage |
| --- | ---: | ---: | ---: |
| RC1 pcm2 | 464 | 548 | 5 601 |
| RC2 pcm-spaced | 455 | 548 | 5 592 |

Dans les deux cas, WGC était de nouveau actif après la perte puis le retour de la cible. RC1 attendait encore la qualification de Game. RC2 avait fini ses injections. Aucun des deux journaux ne donne le ticket bloqué ni le jalon du worker. La supervision a constaté une sortie forcée du Recorder, code 125, sans publication Recorded. Les deux verdicts historiques restent INCOMPLETE / INVALID_TEST. Un retrait antérieur à STOP pourrait encore occuper le worker.

Sur l’image instrumentée `3ea144a`, les trois observations terminées de `close-trace.json` et `close-recovery.json` montrent respectivement les tickets 3, 3 et 2, tous à `references.released`. Le temps du dernier retrait à la photographie après join est proche de 33 ms. Ces traces ne reproduisent pas l’incident. Un emplacement réutilisé conserve seulement la dernière génération retirée.

## Threads et références

1. [La boucle vidéo](../../libobs/obs-video.c#L1135) traite les messages Windows entre les ticks. En sortie, [le même thread](../../libobs/obs-video.c#L1057) appelle la fermeture des captures, puis détruit le dispatcher et quitte WinRT. Le module reste chargé pendant le join.
2. La capture de fenêtre [FreeThreaded](../winrt-capture.cpp#L658) interroge le pool depuis le thread graphique. Elle n’abonne pas les gestionnaires applicatifs `FrameArrived` et `Closed` du chemin historique. Les callbacks de perte du périphérique peuvent provoquer un retrait. Les notifications internes de Windows ne sont pas observées par cette sonde.
3. [Le retrait](../winrt-capture.cpp#L375) transfère les références à un emplacement réservé. [Le worker MTA](../owned-close-queue.hpp#L83) exécute successivement la fermeture du pool, celle de la session et la remise à zéro des références restantes, hors verrou de file. Il ne rend l’emplacement libre qu’après ces opérations. Un seul appel lent peut donc retenir les générations suivantes.
4. Le `GraphicsCaptureItem` reste sur son dispatcher. Sa collecte intervient après libération des références du worker, lors d’un tick, d’une réutilisation ou après le join. [StopAndJoin](../owned-close-queue.hpp#L223) signale le dépassement de cinq secondes hors verrou, puis attend toujours le worker. Il n’exécute aucune boucle explicite de traitement des messages pendant cette attente.

## Reproduction CPU

[TwoTicketDrain](owned-close-queue-tests.cpp) utilise la file du produit avec deux emplacements et des objets simulés. Le premier retrait est bloqué à un jalon choisi. Le second reste en attente. Le test ordinaire emploie une barrière et une échéance d’observation nulle. Il vérifie l’identité des deux tickets, la retenue des deux références du dispatcher, l’absence de retour anticipé et le démarrage du second retrait après libération du premier. La garde de deux secondes des objets simulés fait échouer le test si le déblocage prévu ne survient pas.

| Premier jalon contrôlé | Suite | Alerte avec les trois compteurs 0 / 1 / 1 |
| --- | --- | --- |
| `delay.begin` | Fin du délai simulé avant tout appel à Windows | Oui |
| `device.release` | Retour tardif du destructeur de la référence simulée | Oui |
| `pool.close` | Attente sans progression spontanée, annulée dans le double de test | Oui |
| `session.close` | Le dispatcher simulé attend lui-même la fin du worker. L’observateur ne peut pas traiter son callback. Le test annule la dépendance simulée. | Oui |
| `session.close` | Le dispatcher créateur traite le même callback avant le join | Non |

Le dernier couple de tests illustre une dépendance possible. Il ne démontre pas qu’un callback WinRT réel attend le dispatcher. Chaque essai se termine par le join puis la collecte des deux objets par leur propriétaire. Le test de durée optionnel utilise une horloge réelle avec le délai de 6 500 ms et le seuil de 5 000 ms.

Dans un environnement MSVC x64 à la racine du fork, exécuter les commandes suivantes.

```powershell
New-Item -ItemType Directory -Force libobs-winrt/build_wgc_cpu | Out-Null
cl.exe /nologo /std:c++17 /EHsc /utf-8 /O2 /W4 /WX /DNDEBUG /Folibobs-winrt/build_wgc_cpu/owned-close-queue-tests.obj /Felibobs-winrt/build_wgc_cpu/owned-close-queue-tests.exe libobs-winrt/tests/owned-close-queue-tests.cpp
if ($LASTEXITCODE) { throw 'Échec de compilation' }
./libobs-winrt/build_wgc_cpu/owned-close-queue-tests.exe
./libobs-winrt/build_wgc_cpu/owned-close-queue-tests.exe --calibrate-delay
```

MSVC 14.52.37025 x64 et SDK 10.0.22621.0 ont donné 122 contrôles réussis, avec 24 répétitions identiques. La calibration séparée a relevé 5 003 ms entre l’entrée dans le drainage et l’alerte, puis 6 513 ms au total entre le premier retrait et la fin du join. La durée varie selon l’ordonnancement. La traduction de `winrt-capture.cpp` en objet a réussi avec les en-têtes générés et la définition C++17 indiquée dans [la note de sonde](close-witness.md). Ces tests n’exécutent ni WinRT ni Recorder.

## Essai comparatif sur une autre image

Sur le binaire issu du commit de diagnostic `556d654`, utiliser le scénario `wgc` de 18 s, avec la cible active jusqu’à STOP et le chemin FreeThreaded. Comparer un essai témoin avec seulement `VOIDGLASS_WGC_CLOSE_WITNESS=1` et un autre avec, en plus, `VOIDGLASS_WGC_CLOSE_DELAY_TICKET=1`. Relever les empreintes des deux prises et vérifier l’identité du ticket dans chaque journal.

Le second réglage sélectionne un numéro de réservation, pas un rang de fermeture. Les valeurs décimales de 1 à 4 294 967 295 sans zéro initial sont admises. L’absence de témoin, une valeur invalide ou un ticket absent entraînent zéro délai. La sélection est lue avant le démarrage du worker. Elle ne modifie aucun délai de supervision. Au maximum une pause de 6 500 ms est demandée sur le worker entre `worker` et le premier appel de fermeture. Le réveil dépend de l’ordonnancement. La pause retient les références et peut modifier l’ordre des traitements, y compris si le ticket se termine bien avant STOP.

- Si le retrait coïncide avec STOP, attendre `phase=waiting`, `last=delay.begin`, puis `phase=joined` avec `delay.end` et `last=references.released`. Le contrôle à une seule fenêtre peut indiquer `pending=0 closing=1`. Il vérifie le passage du seuil puis le retour sûr. La reproduction à deux tickets est séparée.
- `drainQpc` est lu avant le join. `origin` indique le chemin de retrait. La ligne `[VGWGC.drain] phase=collected` confirme le retour de la collecte. Contrôler `delayTicket`, `applied`, puis la publication Recorded et la sortie du Recorder dans leurs propres reçus. Une injection sans `delay.begin` visible à l’alerte ne prouve pas l’attente provoquée à cet instant.
- Pour enquêter sur le défaut d’origine, laisser le délai désactivé. À la prochaine attente naturelle, corréler le ticket en cours, le ticket encore au jalon `retire` et le dernier jalon de fermeture ou de libération. Ne déduire aucune cause Windows des seuls compteurs.

**Recommandation.** Conserver le join, l’affinité des références et la supervision. Une pompe de messages ajoutée lors du drainage peut réintroduire des callbacks dans des sources déjà en destruction. Une modification de ce cycle de vie demande d’abord la preuve d’une dépendance réelle au dispatcher et une analyse de la réentrance.
