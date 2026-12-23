
> [!NOTE]
> ### SHIELD: The Undefined End
>
> Active development is on hold until summer 2027
> (July/August) at the earliest, for personal and
> financial reasons.
>
> All SHIELD projects remain free and open source.
> Community contributions are still welcome.
>
> No confirmed return date.
>
> — Shield-77



# Shield Photo

Shield Photo affiche les images de la carte SD directement sur 3DS, y compris Old 3DS et 2DS. Les photos d'origine restent inchangées. L'application lit les **JPEG et PNG** ; elle ne lit pas HEIC/HEIF ni les PNG entrelacés.

## Télécharger / Download

**[ShieldPhoto-v0.1.2.cia (v1)](https://github.com/Shield-77/Shield-Lecteur-d-images-2d-3d/releases/download/v1/ShieldPhoto-v0.1.2.cia)** · [Toutes les releases](https://github.com/Shield-77/Shield-Lecteur-d-images-2d-3d/releases)

Sur une 3DS modifiée, ouvrir FBI > Remote Install > Scan QR Code.

<img src="docs/cia-qr.svg" width="220" alt="QR code FBI vers le CIA v1" />

## Version actuelle

La dernière release est **[v1](https://github.com/Shield-77/Shield-Lecteur-d-images-2d-3d/releases/tag/v1)**, avec le fichier `ShieldPhoto-v0.1.2.cia`. La version affichée dans l'application est v0.1.2 ; le Title ID est `000400000A210200` et la version interne du CIA est 18.

## Utilisation

- **Haut/Bas** choisit une image ou un dossier, **A** l'ouvre, **B** revient.
- Pendant l'affichage : **L/R** dézoome ou zoome de 100 à 400 %, **X** tourne l'image, **Gauche/Droite** passe à l'image voisine. Le Circle Pad déplace une image zoomée.
- **START** quitte. Un guide apparaît au premier lancement.
- Les dossiers s'affichent avant les images ; les images sont classées par date récente.

Sur certains modèles 3D, le curseur de profondeur place la photo sur un plan stéréoscopique. **Le contenu d'une image 2D n'est pas transformé en véritable scène 3D**. Sur 2DS, l'affichage reste en 2D. Les très grandes images sont réduites pendant le décodage pour respecter la mémoire disponible.

## Code source et licences

Le code de la release est dans [`source/`](source/) ; `Makefile`, `include/`, `assets/` et les scripts nécessaires sont également présents. Le fanart local `callie.jpg` n'est pas distribué dans ce dépôt et n'est pas nécessaire à la compilation. Aucun outil `makerom` exécutable n'est redistribué.

Installer devkitPro/devkitARM, libctru, libjpeg, libpng, `makerom` compatible et `bannertool`, puis lancer `make cia` ; fournir `MAKEROM=/chemin/vers/makerom` si nécessaire. Le code propre au projet est sous [GPLv3](LICENSE). Les visuels SHIELD et le nom du projet restent l'identité de Shield-77 ; une modification doit être présentée comme telle. Le code a été généré avec l'aide de Codex et testé sur matériel par Shield-77 selon ses releases.

## Développement

Le code a été généré avec l'aide d'OpenAI Codex, un assistant de programmation par IA. SHIELD-77 conçoit les fonctionnalités et teste les applications sur console.
