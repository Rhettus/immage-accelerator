# Déployer morfPhoto avec Docker

*Lire dans une autre langue : [English](../en/DOCKER.md) · **Français** (ce document).*

L'image contient tout ce dont morfPhoto a besoin (Qt, le pilote SQLite et ExifTool). Elle fonctionne sur
`linux/amd64` et `linux/arm64`, y compris sur la plupart des NAS.

## Prérequis

- Docker avec le plugin Compose (`docker compose version` doit afficher une version).
- Un dossier de photos sur la machine hôte.

## 1. Récupérer les fichiers

Créez un dossier pour le déploiement, puis copiez-y [`docker-compose.yml`](../../docker-compose.yml) et
[`.env.example`](../../.env.example) depuis ce dépôt.

```sh
mkdir morfphoto && cd morfphoto
# copier ici docker-compose.yml et .env.example
cp .env.example .env
```

## 2. Configurer

Modifiez `.env` :

| Réglage | Obligatoire | Description |
|---------|-------------|-------------|
| `PHOTOS_DIR` | Oui | Chemin absolu du dossier de photos sur l'hôte. Il doit déjà exister. |
| `PUID`, `PGID` | Non | Compte d'exécution du service. Il doit pouvoir lire `PHOTOS_DIR`. Défaut `1000`. |
| `MORFPHOTO_PORT` | Non | Port publié sur l'hôte. Défaut `8793`. |
| `MORFPHOTO_API_KEY` | Non | Clé protégeant l'API, pour les images qui la prennent en charge. Vide = aucune clé. |
| `MORFPHOTO_EXIF_WORKERS` | Non | Nombre de lectures ExifTool simultanées (1–4). Valeur par défaut `2`. |
| `MORFPHOTO_IMAGE` | Non | Image à exécuter, par exemple pour figer une version. |

Pour un déploiement existant, ajouter la variable d’environnement
`MORFPHOTO_EXIF_WORKERS` dans `docker-compose.yml` avant de la définir dans
`.env`. Recréer le conteneur après chaque modification de la valeur.

Pour trouver les bonnes valeurs de `PUID` et `PGID`, lancez `id` avec un compte qui peut lire les photos :

```sh
id
# uid=1000(photos) gid=1000(photos) ...
```

Pour générer une clé d'API :

```sh
openssl rand -hex 32
```

Gardez `.env` privé s'il contient une clé.

## 3. Démarrer

```sh
docker compose pull
docker compose up -d
```

Au premier démarrage, morfPhoto déclare `/photos` et lance l'indexation. Une grande photothèque peut prendre
du temps, car les métadonnées de chaque photo sont lues. Aux démarrages suivants,
le conteneur sert l’index existant dès l’ouverture. La surveillance suit les changements
en fonctionnement et une passe quotidienne rattrape ceux effectués pendant l’arrêt.
Pour un rattrapage immédiat, demander une passe incrémentale avec `POST /api/v1/index`.

## 4. Vérifier le fonctionnement

```sh
docker compose ps                                       # STATUS doit passer à « healthy »
curl http://127.0.0.1:8793/healthz                      # {"status":"ok"}
curl http://127.0.0.1:8793/api/v1/index/status          # progression de l'indexation
curl http://127.0.0.1:8793/api/v1/photos/summary        # compteurs de photos
```

Si vous avez défini une clé d'API, ajoutez-la aux requêtes :

```sh
curl -H "Authorization: Bearer VOTRE_CLE" http://127.0.0.1:8793/api/v1/photos/summary
```

## HTTPS facultatif

Copiez [`docker-compose.tls.yml`](../../docker-compose.tls.yml) dans le dossier
de déploiement. Avec une image qui inclut Caddy, cette surcharge active HTTPS
sur le port publié (8793 par défaut) et limite l’accès direct à morfPhoto à
l’interface de bouclage du conteneur. Elle est compatible avec les surcharges
pour les vignettes et CLIP.

Ajoutez ces valeurs dans `.env` :

| Variable | Description |
|----------|-------------|
| `MORFPHOTO_TLS_HOSTNAME` | Nom DNS couvert par le certificat et utilisé par Immage. |
| `MORFPHOTO_TLS_CERT_FILE` | Chemin absolu sur l’hôte de la chaîne de certificats PEM, certificat du serveur en premier. |
| `MORFPHOTO_TLS_KEY_FILE` | Chemin absolu sur l’hôte de la clé privée PEM correspondante, sans chiffrement. |
| `MORFPHOTO_TLS_CA_FILE` | Chemin absolu facultatif d’un fichier PEM d’autorités de certification pour le contrôle d’intégrité avec une CA privée. Par défaut, le contrôle utilise le magasin de confiance de l’image. |

Compose monte les fichiers en lecture seule. Donnez les droits de lecture aux
`PUID` et `PGID` configurés en préservant la confidentialité de la clé privée.
Ajoutez la surcharge TLS à vos commandes Compose :

```sh
docker compose -f docker-compose.yml -f docker-compose.tls.yml up -d
docker compose -f docker-compose.yml -f docker-compose.tls.yml ps
curl https://photos.example.com:8793/healthz
```

Pour une CA privée, utilisez `--cacert /chemin/vers/ca.pem` avec curl. Dans
Immage, réglez l’URL de l’accélérateur sur `https://photos.example.com:8793`
avec votre nom d’hôte et votre port, et conservez la clé Bearer existante.
Installez également la CA privée dans le magasin de confiance du système sur
chaque ordinateur qui exécute Immage.

Vous gérez le renouvellement du certificat. Après le remplacement des fichiers,
recréez le conteneur pour les recharger, y compris après un remplacement
atomique. Utilisez les mêmes fichiers Compose qu’au déploiement :

```sh
docker compose -f docker-compose.yml -f docker-compose.tls.yml up -d --force-recreate
```

### Utiliser un certificat Let’s Encrypt sur un NAS privé

Choisissez un nom d’hôte sous un domaine que vous contrôlez, par exemple
`photos.example.net`. Configurez le DNS local ou celui du VPN pour que les
ordinateurs qui exécutent Immage résolvent ce nom vers le NAS. Le défi DNS-01
vérifie un enregistrement TXT public. Le NAS peut rester privé sans redirection
de ports. [Documentation de Let’s Encrypt sur DNS-01](https://letsencrypt.org/docs/challenge-types/#dns-01-challenge)

1. Installez [Certbot](https://certbot.eff.org/) sur le NAS ou sur un poste
   d’administration. Demandez le certificat avec votre propre nom d’hôte.

   ```sh
   sudo certbot certonly --manual --preferred-challenges dns -d photos.example.net
   ```

2. Ajoutez dans votre zone DNS publique l’enregistrement TXT affiché par
   Certbot pour `_acme-challenge.photos.example.net`. Attendez qu’il soit
   visible dans le DNS public avant de continuer dans Certbot. Supprimez
   l’enregistrement de validation après l’émission du certificat.
3. Copiez le contenu de `fullchain.pem` et `privkey.pem` dans des fichiers
   à accès restreint sur le NAS. Certbot affiche leurs chemins après
   l’émission. Renseignez les chemins sur le NAS de `fullchain.pem` dans
   `MORFPHOTO_TLS_CERT_FILE` et de `privkey.pem` dans
   `MORFPHOTO_TLS_KEY_FILE`. Donnez à l’utilisateur du conteneur les droits
   de lecture sur les deux fichiers. Laissez `MORFPHOTO_TLS_CA_FILE` vide.
4. Démarrez le service avec la surcharge TLS ci-dessus. Depuis un ordinateur
   qui exécute Immage, lancez `curl https://photos.example.net:8793/healthz`
   avec votre nom d’hôte et votre port publié. Saisissez la même URL HTTPS
   sans `/healthz` dans Immage et conservez votre clé d’API.

Certbot s’exécute en dehors de morfPhoto. Pour renouveler un certificat manuel,
relancez la même commande et effectuez la nouvelle validation TXT à la demande
de Certbot. Remplacez les deux fichiers PEM et recréez le conteneur avec les
mêmes surcharges Compose. Pour automatiser le renouvellement, utilisez le
module DNS Certbot de votre fournisseur et un script de déploiement qui met
à jour les fichiers du NAS et recrée le conteneur après chaque renouvellement
réussi. [Modules DNS et scripts de renouvellement Certbot](https://eff-certbot.readthedocs.io/en/stable/using.html#renewing-certificates)

## Cache facultatif des vignettes

Pour stocker les vignettes sur le disque des photos, définir
`MORFPHOTO_THUMBNAIL_DIR=/storage/morfphoto/thumbnail-cache` dans `.env`.
Créer ce répertoire avec les droits d’écriture pour l’UID et le GID du service.
Copier `docker-compose.thumbnails.yml` sous le nom `docker-compose.override.yml`
à côté du fichier Compose principal, puis recréer le conteneur. Ce fichier
monte le répertoire hôte sur `/thumbnail-cache`. L’index reste dans `/data`.

Lorsque le cache est activé, morfPhoto le préremplit en arrière-plan à partir
de l’index existant. Le préremplissage démarre sans requête d’un client, cède
la priorité à l’indexation et cesse d’ajouter des aperçus aux sous-répertoires
pleins. Un aperçu demandé par un client peut évincer une ancienne entrée.
Le cache comporte 4 096 sous-répertoires, chacun limité à 2 Mio. Sous 512 Mio
d’espace disponible, morfPhoto suspend les écritures. Régler
`MORFPHOTO_THUMBNAIL_WORKERS` dans `.env` pour choisir de un à quatre
travailleurs en arrière-plan (quatre par défaut). L’état de l’index indique
leur nombre ainsi que les aperçus vérifiés et écrits depuis le démarrage.

## Mettre à jour

```sh
docker compose pull
docker compose up -d
```

La base est conservée.

## Sauvegarder la base

```sh
docker compose stop
docker run --rm -v morfphoto-data:/data:ro -v "$PWD":/backup debian:trixie-slim \
    tar czf /backup/morfphoto-data.tar.gz -C /data .
docker compose start
```

## Désinstaller

```sh
docker compose down      # retire le conteneur et conserve la base
docker compose down -v   # supprime aussi la base
```

Vos photos ne sont jamais modifiées ni supprimées.

## Limites

- Le dossier de photos est monté en lecture seule : `PUT` et `DELETE /api/v1/context` renvoient une erreur. Les
  fichiers `.morfphoto.json` existants restent lus.
- Les sources SMB (`POST /api/v1/sources`) ne sont pas disponibles dans le conteneur. Montez le partage sur
  l'hôte et faites pointer `PHOTOS_DIR` dessus.
- L'annonce sur le réseau local via morfBeacon est désactivée.

## Dépannage

| Symptôme | Que faire |
|----------|-----------|
| `Set PHOTOS_DIR in .env` | `.env` est absent, ou n'est pas dans le même dossier que `docker-compose.yml`. |
| Le montage échoue au démarrage | `PHOTOS_DIR` n'existe pas sur l'hôte. |
| Aucune photo trouvée | Vérifiez que `PUID` et `PGID` peuvent lire `PHOTOS_DIR`, puis lisez `docker compose logs morfphoto`. |
| Le port est déjà utilisé | Changez `MORFPHOTO_PORT` dans `.env`, puis lancez `docker compose up -d`. |
| `docker compose pull` est refusé | L'image est privée ou son nom est erroné. Vérifiez `MORFPHOTO_IMAGE`. |
