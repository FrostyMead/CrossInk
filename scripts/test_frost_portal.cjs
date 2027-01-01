// Run after scripts/build_web.py with playwright-core and Chrome installed.
const { chromium } = require("playwright-core");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const { gunzipSync } = require("node:zlib");
function pageAsset(name) {
  const source = fs.readFileSync("src/network/html/" + name + ".generated.h", "utf8");
  return gunzipSync(Buffer.from(source.match(/0x[0-9a-f]{2}/g).map(Number)));
}
async function run() {
  const browser = await chromium.launch({ channel: "chrome" });
  try {
    const page = await browser.newPage({ viewport: { width: 390, height: 844 } });
    page.setDefaultTimeout(20000);
    const errors = [], created = [], uploads = [];
    page.on("dialog", async dialog => {errors.push(dialog.message()); await dialog.dismiss();});
    await page.addInitScript(() => {
      window.WebSocket = class {
        constructor() {setTimeout(() => this.onerror(new Event("error")), 10);}
        close() {}
      };
    });
    page.on("pageerror", err => errors.push(err.message));
    const pages = { "/": pageAsset("HomePageHtml"), "/files": pageAsset("FilesPageHtml") };
    const JSZip = require("../src/network/html/js/jszip.min.js");
    const zip = new JSZip();
    zip.file("OPS/book.opf", '<package><title>Winter</title><creator>A. Frost</creator><item href="../art.png" properties="cover-image"/></package>');
    zip.file("art.png", fs.readFileSync("web/assets/logo.png"));
    zip.file("chapter.txt", Buffer.alloc(200000), {compression:"STORE"});
    const epub = await zip.generateAsync({type:"nodebuffer",compression:"DEFLATE"});
    const cbz = await new JSZip().file("page-10.png","invalid").file("page-2.png",fs.readFileSync("web/assets/logo.png"))
      .generateAsync({type:"nodebuffer",comment:"test"});
    let received = 0;
    await page.route("**/*", route => {
      const url = new URL(route.request().url()), path = url.pathname;
      if (pages[path]) return route.fulfill({ contentType: "text/html", body: pages[path] });
      if (path === "/style.css") return route.fulfill({ contentType: "text/css", body: pageAsset("StyleCss") });
      if (path === "/js/jszip.min.js") return route.fulfill({ path: "src/network/html/js/jszip.min.js" });
      if (path === "/api/status") return route.fulfill({ json: { device: "X3", version: "1.0.3" } });
      if (path === "/download") {
        const start = Number(url.searchParams.get("offset")), n = Number(url.searchParams.get("length"));
        received += n;
        const archive = url.searchParams.get("path").endsWith(".cbz") ? cbz : epub;
        return route.fulfill({body:archive.subarray(start,start+n),headers:{"content-length":String(n)}});
      }
      if (path === "/api/files") {
        const folder = url.searchParams.get("path");
        if (folder === "/Series") return route.fulfill({json:[{name:"Vol 1.cbz",size:cbz.length}]});
        if (folder === "/Shelf") return route.fulfill({json:[
          {name:"Volume.epub",size:epub.length}, {name:"Notes.txt",size:20}, {name:"Broken.epub",size:4}
        ]});
        return route.fulfill({ json: folder === "/" && uploads.length >= 2 ? [{name:"Books",isDirectory:true},{name:"Comics",isDirectory:true}] : folder === "/" ? [] : [{
          name: folder === "/Books" ? "Test.txt" : "Test - Guided.epub", size: 10, isDirectory: false
        }] });
      }
      if (path === "/upload") {
        uploads.push([url.searchParams.get("path"),route.request().postDataBuffer().toString("latin1").match(/filename="([^"]+)"/)[1]]);
        return route.fulfill({body:"OK"});
      }
      if (path === "/mkdir") {
        created.push(route.request().postData());
        return route.fulfill({ body: "OK" });
      }
      if (url.hostname === "api.github.com") return route.fulfill({ json: {
        tag_name: "v1.5.1", assets: [{ name: "firmware-x3-x4-v1.5.1.bin", digest: "sha256:" + "a".repeat(64), size: 123 }]
      } });
      return route.fulfill({ status: 404 });
    });
    await page.goto("http://reader.test/");
    await page.click("#checkRelease");
    await page.waitForFunction(() => document.querySelector("#updateStatus").textContent.includes("1.5.1"));
    assert.equal(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth), true);
    await page.click("text=Add books");
    await page.waitForSelector("#uploadModal.open");
    assert.equal(await page.textContent("#uploadPathDisplay"), "/Books");
    await page.setInputFiles("#fileInput", {name:"Test.txt",mimeType:"text/plain",buffer:Buffer.from("hello")});
    await Promise.all([page.waitForResponse(r => r.url().includes("/upload?")),page.click("#uploadBtn")]);
    assert.deepEqual(uploads[0], ["/Books","Test (2).txt"]);
    await page.goto("http://reader.test/", {waitUntil:"domcontentloaded"});
    await page.click("text=Add manga");
    await page.waitForSelector("#mangaOptimizerModal.open");
    assert.equal(await page.textContent("#mangaDestination"), "/Comics");
    assert.match(created[0], /Books/);
    assert.match(created[1], /Comics/);
    const result = await page.evaluate(async () => {
      setMangaBusy(true);
      if (!document.getElementById("mangaProgress").offsetWidth) throw new Error("Archive progress is hidden");
      setMangaBusy(false);
      const canvas = document.getElementById("mangaPreviewCanvas");
      const sizes = [[canvas.width, canvas.height]];
      document.getElementById("mangaPreviewOrientation").value = "landscape";
      syncMangaDisplay();
      sizes.push([canvas.width, canvas.height]);
      setDeviceTarget("X4");
      sizes.push([canvas.width, canvas.height]);
      const panels = Array.from({length: 17}, (_, i) => ({label: String(i), blob: new Blob([String(i)])}));
      const chapters = panels.map(({label}, pageIndex) => ({label, pageIndex}));
      const zip = await JSZip.loadAsync(await createMangaEpubBlob(panels, chapters, "A&B", "Test", true));
      const read = path => zip.file("OEBPS/" + path).async("string");
      const sections = await Promise.all([1,2,3].map(i => read("pages/section-0000" + i + ".xhtml")));
      return { sizes, counts: sections.map(s => (s.match(/<img /g) || []).length),
        nav: await read("nav.xhtml"), ncx: await read("toc.ncx"), spine: await read("content.opf") };
    });
    assert.deepEqual(result.sizes, [[528,792],[792,528],[800,480]]);
    assert.deepEqual(result.counts, [8,8,1]);
    for (const toc of [result.nav, result.ncx]) {
      assert.ok(toc.includes("section-00002.xhtml#panel-00009"));
      assert.ok(toc.includes("section-00003.xhtml#panel-00017"));
    }
    assert.match(result.spine, /page-progression-direction="rtl"/);
    await page.evaluate(async () => {
      const canvas = document.createElement("canvas");
      const ctx = canvas.getContext("2d");
      ctx.fillStyle = "#fff"; ctx.fillRect(0,0,300,150);
      ctx.fillStyle = "#000"; ctx.fillRect(20,20,80,80);
      const zip = new JSZip();
      zip.file("page.png", canvas.toDataURL().split(",")[1], {base64:true});
      await loadMangaArchive(new File([await zip.generateAsync({type:"blob"})],"Test.cbz"));
      if (document.querySelector(".manga-optimizer-mode").scrollWidth > document.querySelector(".manga-optimizer-mode").clientWidth + 1) throw new Error("Manga Lab overflows on mobile");
      await buildMangaBook("upload");
    });
    assert.deepEqual(uploads[1], ["/Comics","Test - Guided (2).epub"]);
    await page.goto("http://reader.test/files?path=/Shelf");
    await page.waitForSelector("#book-grid img");
    assert.equal(await page.textContent("#book-grid a[download='Volume.epub'] strong"), "Winter");
    assert.ok(received > 0 && received < epub.length / 2);
    assert.equal(await page.locator("#book-grid b").count(), 2);
    await page.fill("#find-book","winter");
    assert.equal(await page.locator("#book-grid a:visible").count(), 1);
    assert.ok(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth));
    await page.click("#show-list");
    await page.waitForSelector("#file-table tr");
    await page.goto("http://reader.test/files");
    await page.waitForSelector("#book-grid a");
    assert.equal(await page.locator("#book-grid a").count(), 2);
    assert.match(await page.getAttribute("#book-grid a[download='Test.txt']", "href"), /%2FBooks%2FTest.txt/);
    await page.goto("http://reader.test/files?path=/Series");
    await page.waitForSelector("#book-grid img");
    assert.deepEqual(errors, []);
    console.log("Portal transfers, OTA notice, device previews and 17-panel EPUB passed");
  } finally { await browser.close(); }
}
run().catch(error => { console.error(error); process.exitCode = 1; });
