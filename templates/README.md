# NAS templates

Ready-to-use setups for Immage Accelerator on a Synology or Unraid NAS. You do not
need SSH or a hand-made key. Thumbnail caching and CLIP Smart Search are on by
default.

## Synology (Container Manager)

1. Open **Container Manager > Project > Create**.
2. Name the project `immage-accelerator`. Choose a folder for it, such as
   `/volume1/docker/immage-accelerator`. Under **Source**, choose
   **Create docker-compose.yml**, then paste the contents of
   [synology/docker-compose.yml](synology/docker-compose.yml).
3. In the pasted file, change the photo folder (`/volume1/photo` above) to your
   share. Set `PUID` and `PGID` to the account that can read that share and write
   to the project folder. The defaults are for the first DSM user (UID 1026,
   group 100). If unsure, check the UID with `id <user>` over SSH, or ask whoever
   set up the NAS.
4. Click **Next**, then **Done**. The project starts. The first start downloads
   about 608 MB of CLIP model files in the background. The server does not wait
   for that download.
5. Open the container's **Log** and find the line that starts with
   `Immage Accelerator connection code:`. Copy the whole line.

## Unraid

1. Add the template: in **Docker**, open **Add Container**, then choose the
   template from Community Applications (Immage Accelerator), or paste the
   template URL of
   [unraid/immage-accelerator.xml](unraid/immage-accelerator.xml) into the
   template field.
2. Set **Photos** to your photo share (`/mnt/user/photos/` by default). Leave the
   other paths under `appdata` unless you want them elsewhere.
3. Optional: set **Public URL** to the address Immage uses, such as
   `http://tower.local:8793`. Then the log shows a connection code with the
   address already in it.
4. Click **Apply**. Once it runs, open the container's **Logs** and copy the line
   that starts with `Immage Accelerator connection code:`.

## Connect Immage

1. In Immage, open **Preferences > Immage Accelerator** and choose
   **Paste connection**. Paste the connection code from the log. Immage fills in
   the server address and key.
   If the log instead says to set a public URL, type the address in Immage
   (for example `http://192.168.1.20:8793`) and paste only the key from the log.
2. Set **Folder on this computer** to the same photo share mounted on your computer
   (the folder that holds the same photos the container reads).

## Turning CLIP or the thumbnail cache off

- **CLIP:** remove the CLIP folder mapping (`./clip:/clip` on Synology, the
  **CLIP model** path on Unraid) and the `MORFPHOTO_CLIP_DIR` setting, then
  recreate the container. Immage then uses the other Smart Search options.
- **Thumbnail cache:** remove the thumbnail mapping and the
  `MORFPHOTO_THUMBNAIL_CACHE_DIR` setting.

If you change the key or the public URL, restart the container and copy the new
connection code from its log.
