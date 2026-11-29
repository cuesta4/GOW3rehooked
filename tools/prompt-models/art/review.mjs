// SPDX-License-Identifier: GPL-2.0-or-later
import {
    AmbientLight, Box3, CanvasTexture, Color, DirectionalLight, Group, Mesh, MeshBasicMaterial,
    OrthographicCamera, PlaneGeometry, PMREMGenerator, Scene, SRGBColorSpace, Vector3, WebGLRenderer,
} from 'three';
import { GLTFLoader } from 'three/addons/loaders/GLTFLoader.js';
import { OrbitControls } from 'three/addons/controls/OrbitControls.js';

const root = document.getElementById('prompt-review');
const stage = root.querySelector('[data-stage]');
const message = root.querySelector('[data-message]');
const keys = root.querySelector('[data-key-controls]');
const input = root.querySelector('[data-key]');
const entries = [
    ['ABXY', 'Botões frontais do Xbox', ['Y', 'X', 'B', 'A']],
    ['A', 'X do PlayStation', ['A']],
    ['B', 'Círculo', ['B']],
    ['X', 'Quadrado', ['X']],
    ['Y', 'Triângulo', ['Y']],
    ['B repetido', 'Círculo repetido ou segurado', ['B-Repeat']],
    ['RB', 'R1 de interação e R1 segurado', ['RB']],
    ['LB / RB', 'QTE de L1 e R1', ['LB', 'RB']],
    ['LT / RT', 'QTE de L2 e R2', ['LT', 'RT']],
    ['LS / RS', 'Clique de L3 e R3', ['LS', 'RS']],
    ['Tecla', 'Malha quadrada com legenda editável', ['Keycap']],
];

async function run() {
    const packed = Uint8Array.from(atob(document.getElementById('prompt-models-data').textContent), c => c.charCodeAt(0));
    const stream = new Blob([packed]).stream().pipeThrough(new DecompressionStream('gzip'));
    const assets = await new Response(stream).json();
    const renderer = new WebGLRenderer({ antialias: true, alpha: true });
    renderer.setPixelRatio(Math.min(devicePixelRatio, 2));
    renderer.domElement.setAttribute('aria-label', 'Prévia do modelo 3D selecionado');
    stage.prepend(renderer.domElement);
    const scene = new Scene();
    // Broad reflections reveal the actual curvature when the reviewer rotates a button.
    const studio = new Scene();
    studio.background = new Color(.045, .045, .045);
    const panelGeometry = new PlaneGeometry();
    for (const [x,y,z,width,height,brightness,tilt] of [
        [1.9,4.9,6.1, 14.0,5.0, 5.1,-.57], [-4,-1.6,2.5, 1.3,5.0, 1.6,.12],
        [3,-3,-2, 3,1.2, .9,0],
    ]) {
        const panel = new Mesh(panelGeometry, new MeshBasicMaterial({color: new Color(brightness,brightness,brightness)}));
        panel.position.set(x,y,z);
        panel.lookAt(0,0,0);
        panel.rotateZ(tilt);
        panel.scale.set(width,height,1);
        studio.add(panel);
    }
    const pmrem = new PMREMGenerator(renderer);
    scene.environment = pmrem.fromScene(studio, .012).texture;
    pmrem.dispose();
    panelGeometry.dispose();
    studio.children.forEach(panel => panel.material.dispose());
    scene.add(new AmbientLight(0xffffff, .60));
    for (const [color, intensity, position] of [
        [0xfffaf4, 1.35, [-3, 5, 6]],
        [0xe3edfa, .45, [3, -2, 4]],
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
    const size = new Vector3(1,1,1);
    let pose = 'front';
    let keyMaterial;

    function draw() {
        renderer.render(scene, camera);
    }

    function fit() {
        const { width, height } = stage.getBoundingClientRect();
        const aspect = width / height;
        const halfY = Math.max(size.y + size.z*.30, (size.x + size.z*.30)/aspect)*.56;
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
    label.width = label.height = 1024;
    const ink = label.getContext('2d');
    const keyTexture = new CanvasTexture(label);
    keyTexture.flipY = false;
    keyTexture.colorSpace = SRGBColorSpace;
    function rasterize() {
        if (!keyMaterial) return;
        ink.fillStyle = '#070707';
        ink.fillRect(0, 0, label.width, label.height);
        const text = input.value.trim();
        ink.textAlign = 'left';
        ink.textBaseline = 'alphabetic';
        ink.font = '700 512px PromptCinzel';
        const measured = ink.measureText(text);
        const width = measured.actualBoundingBoxLeft + measured.actualBoundingBoxRight;
        const height = measured.actualBoundingBoxAscent + measured.actualBoundingBoxDescent;
        const scale = Math.min(1, label.width*.73/Math.max(1,width), label.height*.46/Math.max(1,height));
        ink.font = `700 ${512*scale}px PromptCinzel`;
        ink.fillStyle = '#dbd9d3';
        const bounds = ink.measureText(text);
        ink.fillText(text, (label.width + bounds.actualBoundingBoxLeft - bounds.actualBoundingBoxRight)/2,
                          (label.height + bounds.actualBoundingBoxAscent - bounds.actualBoundingBoxDescent)/2);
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
            if (name === 'ABXY') {
                const [x,y] = [[0,1],[-1,0],[1,0],[0,-1]][i];
                item.position.set(x*width*.80, y*width*.80, 0);
            } else {
                item.position.x = (i - (objects.length - 1) / 2) * (width + .30);
            }
            if (name === 'LT / RT') item.rotation.x = Math.atan(3);
            composite.add(item);
        });
        const bbox = new Box3().setFromObject(composite);
        composite.position.copy(bbox.getCenter(new Vector3())).negate();
        model.add(composite);
        bbox.getSize(size);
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
    await document.fonts.load('700 512px PromptCinzel');
    await show(entries.findIndex(([name]) => name === 'LB / RB'));
}

function failed(error) {
    message.hidden = false;
    message.textContent = 'Não foi possível desenhar o modelo 3D.';
    console.error(error);
}

run().catch(failed);
