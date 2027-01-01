# FoCom Recomp

[Releases] · [Roadmap (English)](https://github.com/CountSaazbaum/focom-recomp/blob/main/Roadmap.md) · [MIT](LICENSE) · [Third-party notices](THIRD_PARTY.md) · [Build guide](https://github.com/CountSaazbaum/focom-recomp/blob/main/BUILD.md)

[English](#english) · [Deutsch](#deutsch) · [Español](#español) · [Français](#français) · [Italiano](#italiano)

## English

### What does FoCom Recomp offer?

Play **Star Wars: Force Commander 1.1** natively on modern Windows x64 PCs. FoCom Recomp keeps the feel of the original game and uses the models, textures and movies from your own copy.

- **Higher resolutions.** OpenGL 4.0 supports Full HD, WQHD and 4K (3840 × 2160), among other resolutions. Choose your monitor, a supported refresh rate, borderless fullscreen, VSync, anti-aliasing (MSAA or SSAA) and anisotropic filtering.
- **Widescreen and ultrawide.** At 16:9, 21:9 and 32:9, you see more of the battlefield on either side. The vertical field of view stays the same, the HUD stays centered and the camera scrolls at the actual screen edges. The optional expanded HUD shows up to 60 units.
- **Loading screens and cutscenes.** The opening image keeps its original 4:3 proportions. **Enlarge widescreen cutscenes** reduces the black bars embedded in supported movies without stretching the picture. **Skip intro** still lets you watch campaign movies.
- **Performance and diagnostics.** Recompiler and renderer optimizations reduce CPU and GPU work. Some lighting and fog calculations run in parallel. A separate audio thread is available as an experiment. You can display FPS and log performance, freezes and crashes locally.
- **Portable setup.** The launcher offers five languages and builds the game locally without a traditional installer. It checks for updates, creates a backup before switching versions and can reuse unchanged parts of previous builds.

### Download and setup

Download the versioned Windows x64 ZIP from [Releases]. The source archive is for developers. For subsequent updates, `FoCom-Recomp.exe --download-update` saves the ZIP in `recompdata/updates`.

**No game assets are included.** You must read both original discs yourself and supply the official 1.1 patch. This project contains no game executable, patch, images, music, sounds, movies or pretranslated game code. The launcher artwork and sounds also come from your first disc.

**Portable Windows preview.** The native C++ launcher, Python, the compiler and video tools are included. Setup translates your copy locally once and reuses the verified build on later launches.

1. Extract the entire ZIP into its own writable folder. Spaces are fine. If Windows cannot read the path, use a short folder name without special characters.
2. Open `FoCom-Recomp.exe`. Select discs 1 and 2 of the same edition and `FocomUpdate1_1.exe`. Both editions accept ISO and BIN/CUE, even in combination. For BIN files select the CUE file and keep all referenced BIN files beside it. A data-only ISO has no separate CD audio track.
3. Click **Prepare game**. Setup verifies the files, reads the patch without running its installer and builds the game locally. The first build can take a long time. Open the same program for settings and play afterwards.

**Check for updates** compares your version with GitHub `main`. Only published packages are installable. **Install update** downloads and verifies the package, copies all of `recompdata` and restarts the launcher after switching. Allow space for a full copy, the package and the build. Your old installation stays in `FoCom-Backups/<version_date_ID>/previous`. Test your game and saves first. Under **Backups**, select a copy and explicitly confirm deletion. Closing keeps it. Never share backups or `recompdata`.

For an older launcher without this button, close the game and launcher, extract the new ZIP separately and copy all of `recompdata` including the cache into it.

**If Windows blocks a downloaded script**, the launcher can check your original ZIP against the SHA-256 for that GitHub release. The check is optional and sends no files. Only if the ZIP matches and you trust its source, choose **Unblock** in its Windows properties. Extract again into a new folder and copy the entire `recompdata` folder. Keep your backup and security policies. Startup errors are recorded in `recompdata/logs/startup-error.log`.

**Compatibility.** Only German and English game editions have been tested. Setup currently accepts only verified media from those two editions. Spanish, French and Italian editions may work if the game executable is identical and their media gain support. This is untested and cannot be guaranteed. Changing the launcher language does not change the game language.

**Disclaimer.** This unofficial fan project has no affiliation with LucasArts, Lucasfilm or Disney. The full game has yet to be completed in testing. Unknown bugs, crashes and data loss are possible. The code was created with AI assistance and has not been manually reviewed. Use at your own risk. There is no warranty of functionality or compatibility. Liability for damages is excluded to the extent permitted by law.

**AI assistance.** OpenAI Codex and ChatGPT helped with development, debugging and documentation.

Thank you **sp00nz** for your valuable work on [forcecommander], [pcrecomp] and [xwa]. [Crimson Skies] inspired the local recompilation workflow.

## Deutsch

### Was bietet FoCom Recomp?

Mit FoCom Recomp spielst du **Star Wars: Force Commander 1.1** nativ auf modernen Windows-x64-PCs. Die technischen Verbesserungen erhalten das ursprüngliche Spielgefühl. Modelle, Texturen und Filme stammen aus deiner Spielausgabe.

- **Höhere Auflösungen.** OpenGL 4.0 ermöglicht unter anderem Full HD, WQHD und 4K (3840 × 2160). Wähle Monitor, unterstützte Wiederholrate, randloses Vollbild, VSync, Kantenglättung (MSAA oder SSAA) und anisotrope Filterung.
- **Breitbild und Ultrawide.** Bei 16:9, 21:9 und 32:9 siehst du links und rechts mehr vom Schlachtfeld. Das vertikale Sichtfeld bleibt erhalten, das HUD bleibt zentriert. Die Kamera scrollt an den tatsächlichen Bildrändern. Das optionale erweiterte HUD zeigt bis zu 60 Einheiten.
- **Ladebilder und Zwischensequenzen.** Das erste Ladebild behält sein 4:3-Format. **Breitbild-Videos vergrößern** reduziert bei unterstützten Filmen die eingebetteten schwarzen Balken, ohne das Bild zu verzerren. **Intro überspringen** lässt die Kampagnenfilme unangetastet.
- **Leistung und Diagnose.** Der optimierte Recompiler und Renderer entlasten CPU und GPU. Teile der Beleuchtungs- und Nebelberechnung laufen parallel. Ein separater Audio-Thread ist experimentell. Du kannst die FPS einblenden und Leistungsdaten, Hänger und Abstürze lokal protokollieren.
- **Portable Einrichtung.** Der fünfsprachige Launcher erstellt das Spiel lokal ohne klassischen Installer. Er prüft Updates und legt vor dem Wechsel eine Sicherung an. Bei einer erneuten Kompilierung kann er unveränderte Teile wiederverwenden.

### Download und Einrichtung

Lade unter [Releases] das Windows-x64-ZIP mit der Versionsnummer herunter. Das Quellcodearchiv ist für Entwickler. Für spätere Updates kannst du auch `FoCom-Recomp.exe --download-update` ausführen. Die Datei landet in `recompdata/updates`.

**Keine Spielinhalte enthalten.** Du musst beide Original-CDs selbst einlesen und den offiziellen Patch 1.1 selbst bereitstellen. Dieses Projekt enthält weder Spiel-EXE noch Patch, Bilder, Musik, Sounds, Videos oder vorab übersetzten Spielcode. Auch das Bild und die Töne des Launchers kommen von deiner ersten CD.

**Portable Windows-Vorschau.** Der native C++-Launcher, Python, Compiler und Videowerkzeuge sind enthalten. Die erste Einrichtung übersetzt das Spiel lokal. Der spätere Start verwendet den geprüften Build erneut.

1. Entpacke das ganze ZIP in einen eigenen beschreibbaren Ordner. Leerzeichen sind möglich. Falls Windows den Pfad nicht lesen kann, wähle einen kurzen Ordnernamen ohne Sonderzeichen.
2. Öffne `FoCom-Recomp.exe`. Wähle CD 1 und CD 2 derselben Ausgabe und `FocomUpdate1_1.exe`. Beide Ausgaben unterstützen ISO und BIN/CUE, auch gemischt. Bei BIN wählst du die CUE-Datei und lässt alle zugehörigen BIN-Dateien daneben. Eine reine Daten-ISO enthält keine separate CD-Audiospur.
3. Klicke auf **Spiel einrichten**. Die Einrichtung prüft die Dateien, liest den Patch ohne Installer aus und erstellt das Spiel auf deinem Rechner. Das kann beim ersten Mal lange dauern. Danach öffnest du dieselbe EXE für Einstellungen und Spielstart.

**Nach Updates suchen** vergleicht deine Version mit `main` auf GitHub. Nur veröffentlichte Pakete lassen sich installieren. **Update installieren** lädt und prüft das Paket, kopiert den vollständigen Ordner `recompdata` und startet nach dem Wechsel neu. Halte Platz für eine vollständige Kopie, das neue Paket und den Build frei. Die alte Installation bleibt unter `FoCom-Backups/<Version_Datum_ID>/previous` erhalten. Teste das Spiel und deine Spielstände. Unter **Sicherungen** kannst du eine Kopie auswählen und das Löschen ausdrücklich bestätigen. Schließen behält sie. Gib weder Sicherungen noch `recompdata` weiter.

Bei einem älteren Launcher ohne Update-Button zuerst das Spiel und den Launcher schließen, das neue ZIP separat entpacken und den gesamten Ordner `recompdata` samt Cache hineinkopieren.

**Wenn Windows ein heruntergeladenes Skript blockiert**, kann der Launcher das Original-ZIP mit der SHA-256-Prüfsumme des zugehörigen GitHub-Releases vergleichen. Die Prüfung ist freiwillig und überträgt keine Dateien. Wähle **Zulassen** in den Windows-Eigenschaften des ZIPs nur bei passender Prüfsumme und vertrauenswürdiger Quelle. Entpacke es erneut in einen neuen Ordner und kopiere den gesamten Ordner `recompdata` hinein. Behalte deine Sicherung und ändere keine Sicherheitsrichtlinien. Startfehler stehen in `recompdata/logs/startup-error.log`.

**Kompatibilität.** Nur die deutsche und englische Spielausgabe wurden getestet. Die Einrichtung akzeptiert derzeit nur die geprüften Medien dieser beiden Ausgaben. Spanisch, Französisch und Italienisch könnten mit identischer Spiel-EXE funktionieren, sobald die jeweiligen Medien unterstützt werden. Das ist ungetestet und ohne Garantie. Die Sprache des Launchers ändert die Spielsprache nicht.

**Hinweise und Haftung.** Dies ist ein inoffizielles Fanprojekt ohne Verbindung zu LucasArts, Lucasfilm oder Disney. Das Spiel wurde noch nicht vollständig durchgespielt. Unbekannte Fehler, Abstürze und Datenverlust sind möglich. Der Code wurde mit KI-Unterstützung erstellt und nicht von Hand überprüft. Die Nutzung erfolgt auf eigene Gefahr. Es gibt keine Garantie für Funktion oder Kompatibilität. Soweit gesetzlich zulässig, ist die Haftung für Schäden ausgeschlossen.

**KI-Unterstützung.** OpenAI Codex und ChatGPT halfen bei der Entwicklung, der Fehlersuche und der Dokumentation.

Vielen Dank an **sp00nz** für die wertvolle Arbeit an [forcecommander], [pcrecomp] und [xwa]. Das Konzept der lokalen Rekompilierung orientiert sich an [Crimson Skies].

## Español

### ¿Qué ofrece FoCom Recomp?

Juega a **Star Wars: Force Commander 1.1** de forma nativa en equipos modernos con Windows x64. FoCom Recomp conserva la experiencia original y utiliza los modelos, las texturas y los vídeos de tu copia del juego.

- **Mayor resolución.** OpenGL 4.0 admite, entre otras resoluciones, Full HD, WQHD y 4K (3840 × 2160). Puedes elegir el monitor y una frecuencia de actualización compatible, usar la pantalla completa sin bordes y ajustar VSync, el suavizado de bordes (MSAA o SSAA) y el filtro anisotrópico.
- **Pantallas panorámicas y ultrapanorámicas.** En 16:9, 21:9 y 32:9 ves más terreno a ambos lados. El campo de visión vertical se mantiene, el panel de unidades queda centrado y la cámara se desplaza al llegar a los bordes de la pantalla. El panel ampliado opcional muestra hasta 60 unidades.
- **Pantallas de carga y cinemáticas.** La imagen inicial conserva el formato 4:3. **Ampliar vídeos panorámicos** reduce las bandas negras integradas en los vídeos compatibles sin deformar la imagen. **Omitir intro** permite seguir viendo las cinemáticas de la campaña.
- **Rendimiento y diagnóstico.** Las optimizaciones del recompilador y del motor gráfico reducen la carga de la CPU y la GPU. Parte de los cálculos de iluminación y niebla se ejecutan en paralelo. El hilo de audio separado es experimental. Puedes mostrar los FPS y registrar localmente el rendimiento, los bloqueos y los cierres inesperados.
- **Instalación portátil.** El lanzador está disponible en cinco idiomas y recompila el juego en tu equipo sin un instalador convencional. Busca actualizaciones, crea una copia de seguridad antes de cambiar de versión y puede reutilizar las partes que no han cambiado.

### Descarga y configuración

Descarga el ZIP de Windows x64 con el número de versión desde [Releases]. El archivo de código fuente es para desarrolladores. Para futuras actualizaciones, `FoCom-Recomp.exe --download-update` guarda el ZIP en `recompdata/updates`.

**No se incluyen archivos del juego.** Debes leer tus dos CD originales y aportar el parche oficial 1.1. El proyecto no incluye el ejecutable del juego, el parche, imágenes, música, sonidos, vídeos ni código del juego ya traducido. La imagen y los sonidos del lanzador también proceden de tu primer CD.

**Versión portátil de prueba para Windows.** Incluye el lanzador nativo en C++, Python, el compilador y las herramientas de vídeo. El primer inicio recompila tu copia localmente. Los siguientes usan la versión verificada.

1. Extrae todo el ZIP en una carpeta propia con permiso de escritura. Se permiten espacios. Si Windows no puede leer la ruta, elige un nombre corto sin caracteres especiales.
2. Abre `FoCom-Recomp.exe`. Selecciona los discos 1 y 2 de la misma edición y `FocomUpdate1_1.exe`. Ambas ediciones admiten ISO y BIN/CUE, incluso combinados. Para BIN, elige el archivo CUE y deja todos los BIN correspondientes a su lado. Una ISO de datos no incluye una pista de audio de CD separada.
3. Pulsa **Preparar juego**. El programa comprueba los archivos, lee el parche sin ejecutar su instalador y genera el juego en tu equipo. La primera vez puede tardar bastante. Después abre el mismo programa para configurar y jugar.

**Buscar actualizaciones** compara tu versión con `main` en GitHub. Solo se instalan paquetes publicados. **Instalar actualización** descarga y verifica el paquete, copia toda la carpeta `recompdata` y reinicia el lanzador. Deja espacio para la copia, el paquete y la compilación. Se conserva la instalación anterior en `FoCom-Backups/<versión_fecha_ID>/previous`. Prueba tus partidas antes de elegir una copia en **Copias** y confirmar su eliminación. Cerrar conserva la copia. Nunca compartas las copias ni `recompdata`.

Si falta el botón, cierra el juego y el lanzador, extrae el ZIP en otra carpeta y copia allí `recompdata` con su caché.

**Si Windows bloquea un script descargado**, el lanzador puede comparar el SHA-256 del ZIP original con el de la versión de GitHub. La comprobación es opcional y no envía archivos. Solo si coincide y confías en el origen, elige **Desbloquear** en las propiedades del ZIP. Extrae de nuevo en otra carpeta y copia toda la carpeta `recompdata`. Conserva la copia de seguridad y las directivas de seguridad. Registro de inicio en `recompdata/logs/startup-error.log`.

**Compatibilidad.** Solo se han probado las ediciones alemana e inglesa. Por ahora solo se aceptan los discos verificados de esas dos ediciones. Las versiones española, francesa e italiana podrían funcionar si el ejecutable es idéntico y se añade soporte para sus discos. No se han probado y no hay garantía. El idioma del lanzador no cambia el del juego.

**Aviso legal.** Proyecto no oficial de aficionados sin vínculo con LucasArts, Lucasfilm ni Disney. Todavía no se ha completado el juego entero en las pruebas. Puede haber errores desconocidos, cierres inesperados y pérdida de datos. El código se creó con ayuda de IA y no se ha revisado manualmente. El uso corre por tu cuenta y riesgo. No se garantiza el funcionamiento ni la compatibilidad. Se excluye la responsabilidad por daños en la medida permitida por la ley.

**Asistencia de IA.** OpenAI Codex y ChatGPT ayudaron en el desarrollo, la depuración y la documentación.

Gracias a **sp00nz** por su valioso trabajo en [forcecommander], [pcrecomp] y [xwa]. La recompilación local se inspira en [Crimson Skies].

## Français

### Que propose FoCom Recomp ?

Jouez à **Star Wars: Force Commander 1.1** en mode natif sur un PC moderne sous Windows x64. FoCom Recomp préserve les sensations du jeu original et utilise les modèles, les textures et les vidéos de votre exemplaire.

- **Résolutions plus élevées.** OpenGL 4.0 prend notamment en charge le Full HD, le WQHD et la 4K (3840 × 2160). Choisissez votre écran et une fréquence de rafraîchissement compatible. Réglez le mode plein écran sans bordure, la VSync, l’anticrénelage (MSAA ou SSAA) et le filtrage anisotrope.
- **Écrans larges et ultralarges.** En 16:9, 21:9 et 32:9, vous voyez davantage de terrain de chaque côté. Le champ de vision vertical reste identique et l’interface reste centrée. La caméra défile aux bords de l’écran. Le panneau agrandi peut afficher jusqu’à 60 unités.
- **Écrans de chargement et cinématiques.** L’image de démarrage conserve son format 4:3. L’option **Agrandir les cinématiques panoramiques** réduit les bandes noires intégrées aux vidéos compatibles sans déformer l’image. **Passer l’intro** conserve les cinématiques de la campagne.
- **Performances et diagnostic.** Les optimisations du recompilateur et du moteur de rendu allègent la charge du processeur et de la carte graphique. Une partie des calculs d’éclairage et de brouillard s’effectue en parallèle. Le thread audio séparé est expérimental. Vous pouvez afficher les FPS et enregistrer localement les performances, les blocages et les plantages.
- **Installation portable.** Le lanceur, disponible en cinq langues, recompile le jeu sur votre PC sans programme d’installation classique. Il recherche les mises à jour, crée une sauvegarde avant de changer de version et peut réutiliser les éléments inchangés lors de la recompilation.

### Téléchargement et configuration

Téléchargez le ZIP Windows x64 portant le numéro de version depuis [Releases]. Les sources sont destinées aux développeurs. Pour les mises à jour suivantes, `FoCom-Recomp.exe --download-update` enregistre le ZIP dans `recompdata/updates`.

**Aucun contenu du jeu n’est fourni.** Vous devez lire vos deux CD d’origine et fournir le correctif officiel 1.1. Le projet ne contient ni exécutable du jeu, ni correctif, ni images, musique, sons, vidéos ou code du jeu déjà traduit. L’image et les sons du lanceur proviennent aussi de votre premier CD.

**Version portable de test pour Windows.** Le lanceur natif en C++, Python, le compilateur et les outils vidéo sont fournis. Le premier lancement recompile votre copie en local. Les lancements suivants réutilisent cette version vérifiée.

1. Extrayez tout le ZIP dans un dossier dédié accessible en écriture. Les espaces sont acceptés. Si Windows ne peut pas lire le chemin, choisissez un nom court sans caractères spéciaux.
2. Ouvrez `FoCom-Recomp.exe`. Sélectionnez les CD 1 et 2 de la même édition et `FocomUpdate1_1.exe`. Les deux éditions acceptent les formats ISO et BIN/CUE, même combinés. Pour les BIN, sélectionnez le fichier CUE et gardez tous les BIN associés à côté. Une ISO de données ne contient pas de piste audio de CD séparée.
3. Cliquez sur **Préparer le jeu**. Le programme vérifie les fichiers, lit le correctif sans lancer son installateur et construit le jeu sur votre ordinateur. La première opération peut être longue. Rouvrez ensuite le même programme pour régler les options et jouer.

**Vérifier les mises à jour** compare votre version à `main` sur GitHub. Seuls les paquets publiés sont proposés. **Installer la mise à jour** télécharge et vérifie le paquet, copie tout le dossier `recompdata` et relance le lanceur. Prévoyez assez de place pour la copie, le paquet et la compilation. L’ancienne installation reste dans `FoCom-Backups/<version_date_ID>/previous`. Testez vos parties avant de choisir une copie dans **Sauvegardes** et de confirmer sa suppression. Fermer conserve la copie. Ne partagez jamais les copies ni `recompdata`.

Si le bouton manque, fermez le jeu et le lanceur, extrayez le ZIP dans un autre dossier et copiez-y tout `recompdata`, cache compris.

**Si Windows bloque un script téléchargé**, le lanceur peut comparer le SHA-256 du ZIP d’origine à celui de la version GitHub. Cette vérification facultative n’envoie aucun fichier. Si les valeurs correspondent et que la source est fiable, cochez **Débloquer** dans les propriétés du ZIP. Extrayez-le dans un nouveau dossier et copiez tout le dossier `recompdata`. Conservez votre sauvegarde et les stratégies de sécurité. Consultez `recompdata/logs/startup-error.log` en cas d’erreur.

**Compatibilité.** Seules les éditions allemande et anglaise ont été testées. Seuls leurs disques vérifiés sont actuellement acceptés. Les éditions espagnole, française et italienne pourraient fonctionner si leur exécutable est identique et que leurs disques sont pris en charge. Ces éditions restent à tester, sans garantie. La langue du lanceur ne modifie pas celle du jeu.

**Avertissement.** Projet amateur non officiel, sans lien avec LucasArts, Lucasfilm ou Disney. Le jeu n’a pas encore été testé jusqu’au bout. Des bugs inconnus, des plantages et des pertes de données sont possibles. Le code a été créé avec l’aide de l’IA et n’a pas été vérifié manuellement. Utilisation à vos risques et périls, sans garantie de fonctionnement ou de compatibilité. Toute responsabilité pour les dommages est exclue dans les limites prévues par la loi.

**Assistance par IA.** OpenAI Codex et ChatGPT ont aidé au développement, au débogage et à la rédaction de la documentation.

Merci à **sp00nz** pour son précieux travail sur [forcecommander], [pcrecomp] et [xwa]. La recompilation locale s’inspire de [Crimson Skies].

## Italiano

### Cosa offre FoCom Recomp?

Gioca a **Star Wars: Force Commander 1.1** in modo nativo sui moderni PC con Windows x64. FoCom Recomp conserva lo spirito del gioco originale e usa i modelli, le texture e i filmati della tua copia.

- **Risoluzioni più elevate.** OpenGL 4.0 supporta, tra le altre, le risoluzioni Full HD, WQHD e 4K (3840 × 2160). Scegli il monitor e una frequenza di aggiornamento compatibile. Puoi usare lo schermo intero senza bordi e regolare VSync, antialiasing (MSAA o SSAA) e filtro anisotropico.
- **Widescreen e ultrawide.** Nei formati 16:9, 21:9 e 32:9 vedi una porzione più ampia del campo di battaglia su entrambi i lati. Il campo visivo verticale resta invariato e l’interfaccia rimane centrata. La visuale scorre quando il puntatore raggiunge i bordi dello schermo. Il pannello esteso opzionale mostra fino a 60 unità.
- **Schermate di caricamento e filmati.** L’immagine iniziale mantiene il formato 4:3. **Ingrandisci i filmati panoramici** riduce le bande nere incorporate nei filmati compatibili senza deformare l’immagine. **Salta intro** lascia attivi i filmati della campagna.
- **Prestazioni e diagnostica.** Le ottimizzazioni del ricompilatore e del motore grafico riducono il carico su CPU e GPU. Parte dei calcoli per l’illuminazione e la nebbia avviene in parallelo. Il thread audio separato è sperimentale. Puoi visualizzare gli FPS e registrare localmente prestazioni, blocchi e arresti anomali.
- **Installazione portatile.** Il launcher è disponibile in cinque lingue e ricompila il gioco sul tuo PC senza un programma di installazione tradizionale. Cerca gli aggiornamenti, crea una copia di sicurezza prima di cambiare versione e può riutilizzare le parti rimaste invariate.

### Download e configurazione

Scarica da [Releases] lo ZIP per Windows x64 con il numero di versione. Il codice sorgente è destinato agli sviluppatori. Per gli aggiornamenti successivi, `FoCom-Recomp.exe --download-update` salva lo ZIP in `recompdata/updates`.

**Nessun contenuto del gioco è incluso.** Devi leggere i tuoi due CD originali e fornire la patch ufficiale 1.1. Il progetto non include l’eseguibile del gioco, la patch, immagini, musica, suoni, filmati o codice del gioco già tradotto. Anche l’immagine e i suoni del programma di avvio provengono dal tuo primo CD.

**Versione portatile di prova per Windows.** Il launcher nativo in C++, Python, il compilatore e gli strumenti video sono inclusi. Il primo avvio ricompila la tua copia in locale. Gli avvii successivi riutilizzano la versione verificata.

1. Estrai tutto lo ZIP in una cartella dedicata con permessi di scrittura. Gli spazi sono ammessi. Se Windows non riesce a leggere il percorso, scegli un nome breve senza caratteri speciali.
2. Apri `FoCom-Recomp.exe`. Seleziona i dischi 1 e 2 della stessa edizione e `FocomUpdate1_1.exe`. Entrambe le edizioni supportano ISO e BIN/CUE, anche insieme. Per i BIN, seleziona il file CUE e lascia accanto tutti i BIN associati. Una ISO di dati non contiene una traccia audio CD separata.
3. Fai clic su **Prepara gioco**. Il programma verifica i file, legge la patch senza avviare il programma di installazione e compila il gioco sul tuo PC. La prima compilazione può richiedere molto tempo. Poi riapri lo stesso programma per le opzioni e per giocare.

**Cerca aggiornamenti** confronta la versione con `main` su GitHub. Sono disponibili solo pacchetti pubblicati. **Installa aggiornamento** scarica e verifica il pacchetto, copia tutta la cartella `recompdata` e riavvia il launcher. Lascia spazio per la copia, il pacchetto e la compilazione. La versione precedente resta in `FoCom-Backups/<versione_data_ID>/previous`. Prova i salvataggi prima di scegliere una copia in **Backup** e confermare la cancellazione. Chiudendo conserverai la copia. Non condividere mai i backup o `recompdata`.

Se il pulsante manca, chiudi gioco e launcher, estrai lo ZIP in un’altra cartella e copiaci tutto `recompdata`, cache inclusa.

**Se Windows blocca uno script scaricato**, il launcher può confrontare lo SHA-256 dello ZIP originale con quello della versione su GitHub. La verifica è facoltativa e non invia file. Solo se i valori coincidono e ritieni la fonte attendibile, scegli **Annulla blocco** nelle proprietà dello ZIP. Estrai di nuovo in una nuova cartella e copia tutta la cartella `recompdata`. Conserva il backup e i criteri di sicurezza. Gli errori di avvio sono in `recompdata/logs/startup-error.log`.

**Compatibilità.** Solo le edizioni tedesca e inglese sono state provate. Al momento sono accettati solo i dischi verificati di queste due edizioni. Le versioni spagnola, francese e italiana potrebbero funzionare con un eseguibile identico quando i relativi dischi saranno supportati. Non sono state provate e non ci sono garanzie. La lingua del programma di avvio non modifica quella del gioco.

**Avvertenza.** Progetto amatoriale non ufficiale senza legami con LucasArts, Lucasfilm o Disney. Il gioco non è ancora stato completato durante le prove. Sono possibili errori sconosciuti, arresti improvvisi e perdita di dati. Il codice è stato creato con l’aiuto dell’IA e non è stato verificato manualmente. L’uso è a proprio rischio, senza garanzia di funzionamento o compatibilità. La responsabilità per danni è esclusa nei limiti consentiti dalla legge.

**Assistenza IA.** OpenAI Codex e ChatGPT hanno contribuito allo sviluppo, al debug e alla documentazione.

Grazie a **sp00nz** per il prezioso lavoro su [forcecommander], [pcrecomp] e [xwa]. La ricompilazione locale si ispira a [Crimson Skies].

---

**Windows x64** · [Licenses / Lizenzen / Licencias / Licences / Licenze](THIRD_PARTY.md)

[Releases]: https://github.com/CountSaazbaum/focom-recomp/releases
[forcecommander]: https://github.com/sp00nznet/forcecommander
[pcrecomp]: https://github.com/sp00nznet/pcrecomp
[xwa]: https://github.com/sp00nznet/xwa
[Crimson Skies]: https://github.com/nacholuver1/Crimson-Skies-High-Road-To-Revenge-Repo
