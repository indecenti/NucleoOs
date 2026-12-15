// nw-i18n.js — wires Nwriter's UI text into the NucleoOS i18n engine.
// Catalog keys are the English UI strings themselves (see i18n.en.json), so the app's own source stays readable
// and a missing translation simply shows the English text. Document content is never translated.
const SKIP="#editor,.pageheader,.pagefooter,script,style,textarea,.nw-no-tr";
const PREFIX=["Saved to ","DOCX saved to ","DOCX export failed: ","Couldn’t open: ","Couldn't open: ","Couldn’t create folder: ","SD card: "];
let t=null;
try{const I18N=(await import("/nucleo-i18n.js")).default;t=await I18N.init("writer");
  const orig=new WeakMap();
  const tr=s=>{if(!t||typeof s!=="string"||!s)return s;const v=t(s);if(v!==s)return v;
    for(const k of PREFIX)if(s.length>k.length&&s.startsWith(k)){const p=t(k);if(p!==k)return p+s.slice(k.length)}return s};
  const core=/^([^A-Za-zÀ-ɏ]*)([\s\S]*?)(\s*[▾…]?\s*)$/;
  const dom=root=>{root=root||document.body;
    const w=document.createTreeWalker(root,NodeFilter.SHOW_TEXT);let n;const nodes=[];while((n=w.nextNode()))nodes.push(n);
    for(const n of nodes){const p=n.parentElement;if(!p||p.closest(SKIP))continue;const o=orig.has(n)?orig.get(n):n.nodeValue;if(!o||!o.trim())continue;
      const tt=o.trim();let v=tr(tt),out=null;
      if(v!==tt){out=o.replace(tt,v)}else{const m=core.exec(tt);if(m&&m[2]&&m[2]!==tt){const c=tr(m[2]);if(c!==m[2])out=o.replace(tt,m[1]+c+m[3])}}
      if(out!==null){orig.set(n,o);n.nodeValue=out}else if(orig.has(n)){n.nodeValue=o}}
    for(const el of root.querySelectorAll("[title],[placeholder],[aria-label]")){if(el.closest(SKIP))continue;
      for(const a of["title","placeholder","aria-label"]){if(!el.hasAttribute(a))continue;const k="nw"+a.replace("-","");const o=el.dataset[k]!==undefined?el.dataset[k]:el.getAttribute(a);
        const v=tr(o);if(v!==o){el.dataset[k]=o;el.setAttribute(a,v)}else if(el.dataset[k]!==undefined)el.setAttribute(a,el.dataset[k])}}};
  window.NW={tr,dom};
  const refresh=()=>{try{window.rebuildMenus&&window.rebuildMenus()}catch(e){}dom(document.body)};
  refresh();I18N.onChange(refresh);
}catch(e){console.warn("nwriter: i18n unavailable, using English",e)}
