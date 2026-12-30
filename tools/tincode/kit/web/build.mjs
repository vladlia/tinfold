import {build} from "esbuild"
import fs from "node:fs"
const dir = "../swift/Sources/TinCodeKit/Resources/WebRuntime/"
const tables = fs.readFileSync("../../../../compiler/src/tables.tin", "utf8")
const known = fs.readFileSync("../../../../compiler/src/tables/wellknown.tin", "utf8")
const keywords = [...tables.matchAll(/keyword\(out, b"([^"]+)"/g)].map(m => m[1])
const types = [...tables.matchAll(/PrimRow\s*\{\s*name = b"([^"]+)"/g),
  ...known.matchAll(/(?:slice_type|buffer_type) = b"([^"]+)"/g)].map(m => m[1])
if (!keywords.length || !types.length) throw Error("Missing compiler vocabulary")
const define = {TIN_KEYWORDS: JSON.stringify(keywords), TIN_TYPES: JSON.stringify(types)}
const result = await build({define, entryPoints:["index.js"], bundle:true, minify:true, metafile:true,
  outfile: dir+"editor.js", legalComments:"inline"})
const packages = new Set(Object.keys(result.metafile.inputs).map(p=>p.match(/(?:^|.*\/)node_modules\/(?:@[^/]+\/)?[^/]+/)?.[0]).filter(Boolean))
if (!packages.size) throw Error("No bundled package licenses found")
const licenses = Array.from(packages).sort().map(p=>{
  const file = fs.readdirSync(p).find(n=>/^licen[cs]e(\.\w+)?$/i.test(n))
  const name = p.replace(/^.*node_modules\//, "")
  return name+"\n"+fs.readFileSync(p+"/"+file, "utf8")
})
fs.writeFileSync(dir+"editor-licenses.txt",licenses.join("\n"))
// The Explainer of TinStudy uses the same colors, from its own folder.
fs.copyFileSync(dir+"ink.css", "../../../tinstudy/app/Sources/TinStudyApp/Resources/WebRuntime/ink.css")
