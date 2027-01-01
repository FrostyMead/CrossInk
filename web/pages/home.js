const byId = id => document.getElementById(id);
const check = byId("checkRelease");
const instructions = "On your reader, leave File Transfer and open Settings → System → Check for Updates.";

async function fetchStatus() {
  try {
    const response = await fetch("/api/status");
    if (!response.ok) throw new Error();
    const data = await response.json();
    byId("connection").textContent = (data.device || "Reader") + " connected";
    byId("connection").classList.add("online");
    byId("version").textContent = data.version || "";
    byId("serial").textContent = data.serial || "—";
    byId("ip-address").textContent = data.ip || "—";
    byId("free-heap").textContent = data.freeHeap ? data.freeHeap.toLocaleString() + " bytes" : "—";
    check.disabled = false;
  } catch {
    byId("connection").textContent = "Reader unavailable · reconnect and reload";
  }
}

function compareRelease(latest, installed) {
  const parse = value => /^v?(\d+\.\d+\.\d+(?:\.\d+)?)(?:[-+]|$)/i.exec(value)?.[1].split(".").map(Number);
  const a = parse(latest), b = parse(installed);
  if (!a || !b) return null;
  for (let i = 0; i < 4; i++) {
    const delta = (a[i] || 0) - (b[i] || 0);
    if (delta) return Math.sign(delta);
  }
  return /-rc/i.test(installed) ? 1 : 0;
}

check.onclick = async () => {
  const status = byId("updateStatus");
  check.disabled = true;
  status.textContent = "Checking GitHub…";
  const controller = new AbortController();
  const timeout = setTimeout(() => controller.abort(), 12000);
  try {
    const response = await fetch("https://api.github.com/repos/FrostyMead/CrossInk/releases/latest",
      { cache: "no-store", signal: controller.signal });
    if (!response.ok) throw new Error();
    const release = await response.json();
    const tag = release.tag_name;
    const ready = release.assets.some(asset =>
      ["firmware-x3-x4-" + tag + ".bin", "firmware-x3-x4.bin"].includes(asset.name)
      && asset.size > 0 && /^sha256:[a-f0-9]{64}$/i.test(asset.digest));
    const delta = compareRelease(tag, byId("version").textContent);
    if (!ready) status.textContent = "No X3/X4 download with a checksum listed for " + tag + ".";
    else if (delta === 0) status.textContent = "You're up to date with " + tag + ".";
    else if (delta < 0) status.textContent = "Your build is ahead of the latest release (" + tag + ").";
    else status.textContent = (delta === null ? "Latest release is " : "Update available · ") + tag + ". " + instructions;
  } catch {
    status.textContent = "Couldn’t reach GitHub. Connect to the internet and retry. " + instructions;
  } finally {
    clearTimeout(timeout);
    check.disabled = false;
  }
};
fetchStatus();
