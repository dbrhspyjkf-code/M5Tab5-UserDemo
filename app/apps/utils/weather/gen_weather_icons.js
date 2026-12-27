#!/usr/bin/env node
/*
 * gen_weather_icons.js — 和风天气状况图标 → LVGL A8 蒙版 C 数组 (2026-12-27)。
 *
 * oneapp 主页天气图标 (oneapp.js WX_ICON_D, 内嵌 qweather-icons SVG) 的 Tab5
 * 同源移植: 浏览器与渲染 oneapp 的是同一光栅化器 (Chromium/Skia), 每枚按 4x
 * 超采样画到透明 canvas, 取 alpha 通道盒式降采样到目标边长 → 抗锯齿纯蒙版。
 * 固件端 LVGL 9.2 对 A8 图直接拿样式 image_recolor 上色 (非变换路径 = 带蒙版
 * 的纯色填充), 一张蒙版随主题变色, 等价于 oneapp 的 fill: currentColor。
 *
 * 输入: 同目录 qweather_icons.json (16 枚, viewBox 0 0 16 16; 图标来源与许可见其 _source)
 * 输出: 同目录 weather_icons.c (勿手改; 改边长后 weather_icons.h 的 kSize 同步)
 *
 * 用法:
 *   node gen_weather_icons.js [边长px=56] [--preview 预览.png]
 * 依赖: playwright (本机 npm 全局安装即可, 自动经 `npm root -g` 找到) + 其 Chromium
 */
'use strict';
const fs = require('fs');
const path = require('path');

let chromium;
try {
    ({ chromium } = require('playwright'));
} catch (e) {
    const root = require('child_process').execSync('npm root -g').toString().trim();
    ({ chromium } = require(path.join(root, 'playwright')));
}

const ORDER = ['clear', 'clearN', 'partly', 'partlyN', 'overcast', 'shower', 'thunder',
               'rain', 'rainM', 'rainH', 'sleet', 'snow', 'snowH', 'fog', 'haze', 'dust'];
const SS = 4;   // 超采样倍率 (整数, 降采样 = SS×SS 盒式滤波)

const args = process.argv.slice(2);
const size = args.length && !args[0].startsWith('--') ? parseInt(args[0], 10) : 56;
const pvIdx = args.indexOf('--preview');
const previewPath = pvIdx >= 0 ? args[pvIdx + 1] : null;
if (!(size >= 16 && size <= 128)) { console.error('边长须在 16..128'); process.exit(2); }

const here = __dirname;
const src = JSON.parse(fs.readFileSync(path.join(here, 'qweather_icons.json'), 'utf8'));
for (const k of ORDER) {
    if (!Array.isArray(src[k]) || !src[k].length) { console.error('缺图标: ' + k); process.exit(2); }
}

// 页面内: SVG → Image → 透明 canvas → alpha 通道 (base64 带回)
async function rasterAlpha(page, paths, px) {
    const b64 = await page.evaluate(async ({ paths, px, ss }) => {
        const w = px * ss;
        const svg = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16" width="' + w +
                    '" height="' + w + '" fill="#000">' +
                    paths.map(d => '<path d="' + d + '"/>').join('') + '</svg>';
        const url = URL.createObjectURL(new Blob([svg], { type: 'image/svg+xml' }));
        const img = new Image();
        await new Promise((res, rej) => { img.onload = res; img.onerror = rej; img.src = url; });
        const c = document.createElement('canvas');
        c.width = w; c.height = w;
        const ctx = c.getContext('2d');
        ctx.drawImage(img, 0, 0, w, w);
        URL.revokeObjectURL(url);
        const rgba = ctx.getImageData(0, 0, w, w).data;
        const a = new Uint8Array(w * w);
        for (let i = 0; i < a.length; i++) a[i] = rgba[i * 4 + 3];
        let s = '';
        for (let i = 0; i < a.length; i += 0x8000)
            s += String.fromCharCode.apply(null, a.subarray(i, i + 0x8000));
        return btoa(s);
    }, { paths, px, ss: SS });
    return Buffer.from(b64, 'base64');
}

// 整数倍盒式降采样: 每 SS×SS 块取平均 alpha
function downsample(big, px) {
    const w = px * SS, out = Buffer.alloc(px * px), n = SS * SS;
    for (let y = 0; y < px; y++) {
        for (let x = 0; x < px; x++) {
            let sum = 0;
            for (let j = 0; j < SS; j++)
                for (let i = 0; i < SS; i++) sum += big[(y * SS + j) * w + x * SS + i];
            out[y * px + x] = Math.round(sum / n);
        }
    }
    return out;
}

// ── 预览图 (可选): 松绿主题 hero 底 (#204234) + 主文字色 (#F2F7F3)。三排 =
//    ① 固件蒙版放大 4x 点阵 (看抗锯齿像素) ② 固件蒙版原尺寸 (固件实际观感)
//    ③ 浏览器原生矢量同尺寸 (oneapp 同尺寸参考) ──
async function writePreview(previewPath, masks) {
    const browser = await chromium.launch();
    const cellW = size + 12;
    const page = await browser.newPage({
        viewport: { width: ORDER.length * cellW + 12, height: size * 6 + 120 },
        deviceScaleFactor: 1,
    });
    let html = '<body style="margin:0;background:#204234;font:12px -apple-system;color:#7E9486">' +
               '<div class="row" id="mask4"></div><div class="row" id="mask1"></div>' +
               '<div class="row" id="vec"></div></body>';
    await page.setContent(html);
    await page.evaluate(({ keys, masks, size, paths, ink }) => {
        const mkCell = (label) => {
            const d = document.createElement('div');
            d.style.cssText = 'width:' + (size + 12) + 'px;text-align:center';
            d.insertAdjacentHTML('beforeend', '<div style="margin-top:2px">' + label + '</div>');
            return d;
        };
        const paint = (canvas, m) => {
            const ctx = canvas.getContext('2d');
            const im = ctx.createImageData(size, size);
            for (let i = 0; i < size * size; i++) {
                im.data[i * 4] = ink[0]; im.data[i * 4 + 1] = ink[1]; im.data[i * 4 + 2] = ink[2];
                im.data[i * 4 + 3] = m[i];
            }
            ctx.putImageData(im, 0, 0);
        };
        for (const k of keys) {
            const c4 = document.createElement('canvas');
            c4.width = c4.height = size;
            c4.style.cssText = 'width:' + size * 4 + 'px;height:' + size * 4 + 'px;image-rendering:pixelated';
            paint(c4, masks[k]);
            const d4 = mkCell(k);
            d4.style.width = size * 4 + 12 + 'px';
            d4.insertBefore(c4, d4.firstChild);
            document.getElementById('mask4').appendChild(d4);

            const c1 = document.createElement('canvas');
            c1.width = c1.height = size;
            c1.style.cssText = 'width:' + size + 'px;height:' + size + 'px';
            paint(c1, masks[k]);
            const d1 = mkCell(k);
            d1.insertBefore(c1, d1.firstChild);
            document.getElementById('mask1').appendChild(d1);

            const svg = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16" fill="#F2F7F3">' +
                        paths[k].map(d => '<path d="' + d + '"/>').join('') + '</svg>';
            const img = new Image();
            img.src = 'data:image/svg+xml;base64,' + btoa(svg);
            img.style.cssText = 'width:' + size + 'px;height:' + size + 'px';
            const dv = mkCell(k + ' (vector)');
            dv.insertBefore(img, dv.firstChild);
            document.getElementById('vec').appendChild(dv);
        }
        document.querySelectorAll('.row').forEach(r => { r.style.cssText = 'display:flex;padding:6px'; });
    }, { keys: ORDER, masks, size, paths: src, ink: [0xF2, 0xF7, 0xF3] });
    await page.screenshot({ path: previewPath });
    await browser.close();
}

(async () => {
    const browser = await chromium.launch();
    const page = await browser.newPage();
    const masks = {};
    for (const k of ORDER) masks[k] = downsample(await rasterAlpha(page, src[k], size), size);
    await browser.close();

    if (previewPath) await writePreview(previewPath, masks);

    // ── C 数组 ──
    let c = '/* 由 gen_weather_icons.js 生成, 勿手改。源: qweather_icons.json (qweather-icons 16 枚, ' +
            size + 'x' + size + ' A8 蒙版) */\n';
    c += '#include <lvgl.h>\n#include <stdint.h>\n\n';
    for (const k of ORDER) {
        const m = masks[k];
        c += 'static const uint8_t wx_icon_' + k + '_map[] = {\n';
        for (let y = 0; y < size; y++) {
            c += '    ' + Array.from(m.subarray(y * size, (y + 1) * size)).join(',') + ',\n';
        }
        c += '};\n\n';
    }
    for (const k of ORDER) {
        c += 'const lv_image_dsc_t wx_icon_' + k + ' = {\n' +
             '    .header.cf = LV_COLOR_FORMAT_A8,\n' +
             '    .header.magic = LV_IMAGE_HEADER_MAGIC,\n' +
             '    .header.w = ' + size + ',\n' +
             '    .header.h = ' + size + ',\n' +
             '    .data_size = ' + size * size + ',\n' +
             '    .data = wx_icon_' + k + '_map,\n' +
             '};\n\n';
    }
    c += '// wx_icon::image() 按枚举序取 (顺序 = wx_icon::Id)\n';
    c += 'const lv_image_dsc_t* const wx_icon_table[' + ORDER.length + '] = {\n' +
         ORDER.map(k => '    &wx_icon_' + k).join(',\n') + ',\n};\n';
    const outFile = path.join(here, 'weather_icons.c');
    fs.writeFileSync(outFile, c);
    console.log('written ' + outFile + ' (' + ORDER.length + ' icons, ' + size + 'x' + size +
                ' A8, ' + ORDER.length * size * size + ' bytes)');
    if (previewPath) console.log('preview ' + previewPath);
})().catch(e => { console.error(e); process.exit(1); });
