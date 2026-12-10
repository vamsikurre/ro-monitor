"""
RainMaker OTA from the command line: upload an image, start an OTA job, wait.

    python docs/rmaker_ota.py <node_id> <image.bin> "<job/image name>" ["<type>"]

Uses the login saved by esp-rainmaker-cli (`esp-rainmaker-cli login`); needs
`pip install esp-rainmaker-cli`. The CLI's own `otaupgrade` (1.17.0) is broken and
only drives the old param-based OTA service, not OTA jobs; this does what the
dashboard's Firmware Images -> Start OTA Job does. See docs/RAINMAKER_OTA.md.
"""
import base64, hashlib, json, sys, time

import requests
from rmaker_lib import configmanager, node
from rmaker_lib.profile_utils import get_session_with_profile


def api(method, path, body=None, timeout=60):
    hdr = node.Node("-", get_session_with_profile({})).request_header
    r = requests.request(method, configmanager.Config().get_host() + path, headers=hdr,
                         data=None if body is None else json.dumps(body),
                         verify=configmanager.CERT_FILE, timeout=(60, timeout))
    if not r.ok:
        sys.exit(f"{method} {path}: HTTP {r.status_code} {r.text[:300]}")
    return r.json()


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    node_id, img, name = sys.argv[1:4]
    raw = open(img, "rb").read()
    md5 = hashlib.md5(raw).hexdigest()

    # Type defaults to the node's own type, which is what the dashboard groups by.
    typ = sys.argv[4] if len(sys.argv) > 4 else \
        api("GET", f"user/nodes/config?node_id={node_id}")["info"]["type"]

    up = api("POST", "admin/otaimage",
             {"image_name": name, "type": typ, "base64_fwimage": base64.b64encode(raw).decode()},
             timeout=300)
    image_id = up["ota_image_id"]
    rec = next(i for i in api("GET", "admin/otaimage")["ota_images"] if i["ota_image_id"] == image_id)
    print(f"image {image_id}: fw {rec.get('fw_version')} model {rec.get('model')} md5 {rec.get('file_md5')}")
    if rec.get("file_md5") != md5:
        sys.exit(f"md5 mismatch: local {md5} - not starting a job")

    job = api("POST", "admin/otajob", {"ota_job_name": name, "ota_image_id": image_id,
                                       "nodes": [node_id], "force_push": True,
                                       "user_approval": False})
    job_id = job["ota_job_id"]
    print("job", job_id, "started")

    for _ in range(60):   # 10 min
        time.sleep(10)
        j = next((x for x in api("GET", "admin/otajob")["otaJobs"] if x["ota_job_id"] == job_id), {})
        print(j.get("status"), "success", j.get("success_count"), "failed", j.get("failed_count"),
              "|", j.get("additional_info", ""))
        if j.get("success_count") or j.get("failed_count") or j.get("rejected_count"):
            sys.exit(0 if j.get("success_count") else 1)
    sys.exit("timed out waiting - check the dashboard")


if __name__ == "__main__":
    main()
