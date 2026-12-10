# RainMaker OTA from the command line

How to push firmware to an ESP RainMaker node from a PC, without opening
dashboard.rainmaker.espressif.com. Works for any project that uses RainMaker
**OTA jobs** (`esp_rmaker_ota_enable_default()`, topics mode). Worked on the RO hub
on 2026-12-11.

## One-time setup

```powershell
python -m pip install esp-rainmaker-cli     # into your main Python; puts esp-rainmaker-cli on PATH
esp-rainmaker-cli login                     # saves tokens in ~/.espressif/rainmaker
esp-rainmaker-cli getnodes                  # note the node id
```

Your account must be able to call the **admin** OTA APIs: the same account that
uploads images on the RainMaker dashboard can.

## Every release

1. **Commit first, then `idf.py reconfigure build`.** The image version is
   `git describe`. RainMaker refuses an image whose version matches the running one,
   and a plain `build` after a commit can still stamp the old hash.
2. **Check the node has heap for a second TLS session** (~22 KB with
   `CONFIG_MBEDTLS_DYNAMIC_BUFFER`, ~42 KB without). On this hub:
   `curl http://<hub>/api/telemetry` gives `sys.heap_free`. Below ~50 KB, do not bother.
   Reboot the node first and close any open web dashboards:
   ```powershell
   esp-rainmaker-cli setparams <node_id> --data '{\"System\":{\"Reboot\":true}}'
   ```
   (This needs the RainMaker system service enabled with `SYSTEM_SERV_FLAG_REBOOT`.)
3. **Upload and start the job:**
   ```powershell
   python docs/rmaker_ota.py <node_id> build/<app>.bin "<Name>-<n>"
   ```
   It uploads the image (`POST admin/otaimage`), checks that the cloud's MD5 matches
   the local file, starts a job for that one node with `force_push`
   (`POST admin/otajob`), then polls the job until it succeeds or fails. The
   image type defaults to the node's `info.type`.
4. **Confirm on the device.** Check the firmware version it reports, e.g.
   `sys.fw` here, or `esp-rainmaker-cli getnodeconfig <node_id>` → `info.fw_version`.

## The same steps by hand (`raw-api`)

```powershell
esp-rainmaker-cli raw-api --method GET  --api admin/otaimage            # list images
esp-rainmaker-cli raw-api --method GET  --api admin/otajob              # list jobs + status counts
esp-rainmaker-cli raw-api --method POST --api admin/otajob --body-file job.json
```
`job.json`:
`{"ota_job_name":"X-13","ota_image_id":"<id>","nodes":["<node_id>"],"force_push":true,"user_approval":false}`

Uploading an image needs a body over 2 MB (base64 of the .bin):
`{"image_name":..., "type":..., "base64_fwimage":...}`. Use the script for that.

## Gotchas

- **`esp-rainmaker-cli otaupgrade` does not do this.** In 1.17.0 it crashes
  (`'Node' object has no attribute 'upload_ota_image'`). Even when it worked, it
  drove the old parameter-based `esp.service.ota`, which a node using OTA jobs
  does not advertise.
- **A job stuck at `triggered` with `started_count` 0** means the node has not
  picked the job up. Reboot it; it fetches pending jobs on reconnect.
- **Out of memory during the download** (`mbedtls_ssl_setup returned -0x7F00`)
  is a fault of the firmware that is *already running*, so the new image cannot
  fix it. Reboot the node, then start the job within a few minutes.
- If the new image never reaches the cloud, rollback returns the old one after
  about 2 minutes.
