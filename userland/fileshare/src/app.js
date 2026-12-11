"use strict";
const drop = document.getElementById("drop"), pick = document.getElementById("pick"), state = document.getElementById("state");
let busy = false, picking = false;

function send(file, at, all, name = file.name) {
  return new Promise((done, fail) => {
    const x = new XMLHttpRequest(), bar = document.createElement("progress"), label = document.createElement("div");
    label.textContent = `Sending ${at} of ${all}: ${name}`;
    bar.max = 1;
    bar.value = 0;
    state.replaceChildren(label, bar);
    x.upload.onprogress = e => { if (e.lengthComputable) bar.value = e.loaded / e.total; };
    x.onload = () => x.status === 201 ? done() : fail(new Error(x.responseText || "The phone refused the file."));
    x.onerror = () => fail(new Error("The connection to the phone was lost."));
    x.open("PUT", "/upload?name=" + encodeURIComponent(name));
    x.send(file);
  });
}

async function sendAll(list, name) {
  const files = [...list];
  if (busy || !files.length) return;
  busy = true;
  let error = null;
  try {
    for (let i = 0; i < files.length; i++) await send(files[i], i + 1, files.length, name);
  } catch (e) {
    error = e;
  }
  busy = false;
  pick.value = "";
  if (!error) {
    if (name) words.value = "";
    return location.reload();
  }
  const p = document.createElement("div");
  p.className = "bad";
  p.textContent = error.message;
  state.replaceChildren(p);
}

const words = document.getElementById("words");
document.getElementById("note").addEventListener("submit", e => {
  e.preventDefault();
  if (!words.value.trim()) return;
  const t = new Date(), two = n => String(n).padStart(2, "0");
  const day = [t.getFullYear(), two(t.getMonth() + 1), two(t.getDate())].join("-");
  sendAll([new Blob([words.value])], `Text ${day} ${two(t.getHours())}.${two(t.getMinutes())}.txt`);
});

// navigator.clipboard is there only on https pages; the older way works on this one
function copy(text) {
  const box = document.createElement("textarea");
  box.value = text;
  box.readOnly = true;
  box.style.position = "fixed";
  box.style.top = "0";
  box.style.opacity = "0";
  document.body.append(box);
  box.focus({ preventScroll: true });
  box.setSelectionRange(0, text.length);
  const ok = document.execCommand("copy");
  box.remove();
  return ok;
}
for (const b of document.querySelectorAll(".copy")) {
  b.addEventListener("click", () => {
    b.textContent = copy(b.previousElementSibling.textContent) ? "Copied" : "Not copied";
    b.focus({ preventScroll: true });
    setTimeout(() => { b.textContent = "Copy"; }, 2000);
  });
}

// the other device may have sent something meanwhile
const again = () => { if (!busy && !picking && !words.value) location.reload(); };
document.getElementById("again").addEventListener("click", () => { if (!busy) location.reload(); });
document.addEventListener("visibilitychange", () => { if (!document.hidden) again(); });

pick.addEventListener("click", () => { picking = true; });
pick.addEventListener("cancel", () => { picking = false; });
pick.addEventListener("change", () => {
  picking = false;
  sendAll(pick.files);
});
for (const t of ["dragover", "dragenter"]) {
  drop.addEventListener(t, e => { e.preventDefault(); drop.classList.add("over"); });
}
drop.addEventListener("dragleave", () => drop.classList.remove("over"));
drop.addEventListener("drop", e => {
  e.preventDefault();
  drop.classList.remove("over");
  sendAll(e.dataTransfer.files);
});
addEventListener("beforeunload", e => { if (busy) e.preventDefault(); });
