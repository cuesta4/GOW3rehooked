// SPDX-License-Identifier: GPL-2.0-or-later
import {
    AmbientLight, Box3, CanvasTexture, DirectionalLight, Group, OrthographicCamera,
    Scene, SRGBColorSpace, Vector3, WebGLRenderer,
} from 'three';
import { GLTFLoader } from 'three/addons/loaders/GLTFLoader.js';
import { OrbitControls } from 'three/addons/controls/OrbitControls.js';

const root = document.getElementById('prompt-review');
const stage = root.querySelector('[data-stage]');
const message = root.querySelector('[data-message]');
const keys = root.querySelector('[data-key-controls]');
const input = root.querySelector('[data-key]');
const entries = [
    ['A', 'X do PlayStation', ['A']],
    ['B', 'Círculo', ['B']],
    ['X', 'Quadrado', ['X']],
    ['Y', 'Triângulo', ['Y']],
    ['B repetido', 'Círculo repetido ou segurado', ['B-Repeat']],
    ['RB', 'R1 de interação e R1 segurado', ['RB']],
    ['LB / RB', 'QTE de L1 e R1', ['LB', 'RB']],
    ['LT / RT', 'QTE de L2 e R2', ['LT', 'RT']],
    ['LS / RS', 'Clique de L3 e R3', ['LS', 'RS']],
    ['Analógico', 'Analógico esquerdo', ['Left-Stick']],
    ['Tecla', 'Malha quadrada com legenda editável', ['Keycap']],
];

async function run() {
    const assets = JSON.parse(document.getElementById('prompt-models-data').textContent);
    const renderer = new WebGLRenderer({ antialias: true, alpha: true });
    renderer.setPixelRatio(Math.min(devicePixelRatio, 2));
    renderer.domElement.setAttribute('aria-label', 'Prévia do modelo 3D selecionado');
    stage.prepend(renderer.domElement);
    const scene = new Scene();
    scene.add(new AmbientLight(0xffffff, 1.2));
    for (const [color, intensity, position] of [
        [0xffe9d3, 2.3, [3, 4, 7]],
        [0xc8d7ec, .9, [-5, -1, 4]],
        [0xfeb06c, 1.8, [0, 4, -4]],
    ]) {
        const light = new DirectionalLight(color, intensity);
        light.position.set(...position);
        scene.add(light);
    }
    const camera = new OrthographicCamera(-1, 1, 1, -1, .01, 100);
    const controls = new OrbitControls(camera, renderer.domElement);
    controls.enablePan = false;
    controls.minZoom = .65;
    controls.maxZoom = 3.5;
    controls.addEventListener('change', draw);
    const model = new Group();
    scene.add(model);
    const loader = new GLTFLoader();
    const cache = new Map();
    let selection = 0;
    let radius = 1;
    let pose = 'orbit';
    let keyMaterial;

    function draw() {
        renderer.render(scene, camera);
    }

    function fit() {
        const { width, height } = stage.getBoundingClientRect();
        const aspect = width / height;
        const halfY = Math.max(radius * .83, radius * 1.20 / aspect);
        camera.left = -halfY * aspect;
        camera.right = halfY * aspect;
        camera.top = halfY;
        camera.bottom = -halfY;
        renderer.setSize(width, height, false);
        camera.updateProjectionMatrix();
        draw();
    }

    function angle(mode) {
        pose = mode;
        camera.position.set(...(pose === 'front' ? [0, 0, 8] : [2.4, 2.0, 8]));
        camera.zoom = 1;
        controls.target.set(0, 0, 0);
        controls.update();
        camera.updateProjectionMatrix();
        draw();
    }

    async function load(name) {
        if (!cache.has(name)) {
            const bytes = Uint8Array.from(atob(assets[name]), c => c.charCodeAt(0));
            cache.set(name, loader.parseAsync(bytes.buffer, '').then(x => x.scene));
        }
        return cache.get(name);
    }

    const label = document.createElement('canvas');
    label.width = label.height = 256;
    const ink = label.getContext('2d');
    const keyTexture = new CanvasTexture(label);
    keyTexture.flipY = false;
    keyTexture.colorSpace = SRGBColorSpace;
    function rasterize() {
        if (!keyMaterial) return;
        ink.fillStyle = '#070707';
        ink.fillRect(0, 0, 256, 256);
        const text = input.value.trim().toUpperCase();
        ink.font = '700 76px PromptCinzel, Georgia, serif';
        const size = Math.min(76, 76 * 118 / Math.max(1, ink.measureText(text).width));
        ink.font = `700 ${size}px PromptCinzel, Georgia, serif`;
        ink.fillStyle = '#f9f5ee';
        ink.textAlign = 'center';
        ink.textBaseline = 'middle';
        ink.fillText(text, 128, 184);
        keyTexture.needsUpdate = true;
        draw();
    }

    const menu = root.querySelector('[data-choices]');
    const buttons = entries.map(([name], index) => {
        const button = document.createElement('button');
        button.type = 'button';
        button.textContent = name;
        button.addEventListener('click', () => show(index).catch(failed));
        menu.append(button);
        return button;
    });

    async function show(index) {
        const request = ++selection;
        const [name, detail, files] = entries[index];
        buttons.forEach((b, i) => b.setAttribute('aria-pressed', i === index));
        root.querySelector('[data-label]').textContent = name;
        root.querySelector('[data-description]').textContent = detail;
        keys.hidden = files[0] !== 'Keycap';
        const objects = await Promise.all(files.map(load));
        if (request !== selection) return;
        model.clear();
        const composite = new Group();
        objects.forEach((object, i) => {
            const item = new Group();
            object.removeFromParent();
            object.position.set(0, 0, 0);
            const bbox = new Box3().setFromObject(object);
            const center = bbox.getCenter(new Vector3());
            object.position.copy(center).negate();
            item.add(object);
            const width = bbox.max.x - bbox.min.x;
            item.position.x = (i - (objects.length - 1) / 2) * (width + .30);
            composite.add(item);
        });
        const bbox = new Box3().setFromObject(composite);
        composite.position.copy(bbox.getCenter(new Vector3())).negate();
        model.add(composite);
        radius = bbox.getSize(new Vector3()).length() / 2;
        keyMaterial = undefined;
        if (files[0] === 'Keycap') {
            model.traverse(part => {
                if (part.material?.name === 'KeyLegend') keyMaterial = part.material;
            });
            if (keyMaterial) {
                keyMaterial.map = keyMaterial.emissiveMap = keyTexture;
                rasterize();
            }
        }
        message.hidden = true;
        fit();
        angle(pose);
    }

    root.querySelectorAll('[data-angle]').forEach(button => {
        button.addEventListener('click', () => angle(button.dataset.angle));
    });
    root.querySelectorAll('[data-preset]').forEach(button => {
        button.addEventListener('click', () => {
            input.value = button.dataset.preset;
            rasterize();
        });
    });
    input.addEventListener('input', rasterize);
    new ResizeObserver(fit).observe(stage);
    document.fonts.load('700 76px PromptCinzel').then(rasterize);
    await show(entries.length - 1);
}

function failed(error) {
    message.hidden = false;
    message.textContent = 'Não foi possível desenhar o modelo 3D.';
    console.error(error);
}

run().catch(failed);
