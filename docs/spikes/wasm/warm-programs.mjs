// A worker: makes the WebGL programs an app is known to draw with (a file IT_WEBGL_RECORD wrote) before the emulator
// does. Browsers compile a shader they have never seen for 100 to 200 ms, and keep the result for every context of the
// page: compiled here, all together, while the state is still downloading, they cost the emulator a few ms each.
// A list from another version of gles-host-webgl.c's shaders does no harm and no good: record it again.
import { fetchPrograms } from './sets.mjs';

const VERTEX = [[4, 0], [4, 16], [4, 32], [4, 48], [3, 64]], STRIDE = 76;  // its Vertex: part of what gets compiled

function target(gl, depth) {
  const texture = gl.createTexture();
  gl.bindTexture(gl.TEXTURE_2D, texture);
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, 4, 4, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
  gl.bindTexture(gl.TEXTURE_2D, null);
  const framebuffer = gl.createFramebuffer();
  gl.bindFramebuffer(gl.FRAMEBUFFER, framebuffer);
  gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
  if (depth) {
    const buffer = gl.createRenderbuffer();
    gl.bindRenderbuffer(gl.RENDERBUFFER, buffer);
    gl.renderbufferStorage(gl.RENDERBUFFER, gl.DEPTH24_STENCIL8, 4, 4);
    gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, buffer);
  }
  return framebuffer;
}

// Answers in every case, with what came of it.
onmessage = ({ data: url }) => warm(url).catch((e) => `failed: ${e.message}`).then(postMessage);

async function warm(url) {
  const began = performance.now(), list = await fetchPrograms(url);
  if (!list?.length) return 'has no list of programs';
  const gl = new OffscreenCanvas(4, 4).getContext('webgl2', { alpha: false, antialias: false, depth: false, stencil: false });
  if (!gl) return 'no WebGL 2';
  const parallel = gl.getExtension('KHR_parallel_shader_compile'), fetched = performance.now();

  const programs = new Map();
  for (const { vertex, fragment } of list) {
    if (programs.has(vertex + fragment)) continue;
    const program = gl.createProgram();
    for (const [type, source] of [[gl.VERTEX_SHADER, vertex], [gl.FRAGMENT_SHADER, fragment]]) {
      const shader = gl.createShader(type);
      gl.shaderSource(shader, source);
      gl.compileShader(shader);
      gl.attachShader(program, shader);
    }
    gl.linkProgram(program);
    programs.set(vertex + fragment, program);
  }
  gl.flush();
  const pending = () => parallel && [...programs.values()].some((p) => !gl.getProgramParameter(p, parallel.COMPLETION_STATUS_KHR));
  while (pending()) await new Promise((again) => setTimeout(again, 4));

  // The rest is compiled at the first draw, for the blending and the target it is drawn with.
  const compiled = performance.now(), targets = [target(gl, false), target(gl, true)];
  gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer());
  gl.bufferData(gl.ARRAY_BUFFER, STRIDE * 3, gl.STATIC_DRAW);
  VERTEX.forEach(([size, offset], i) => {
    gl.enableVertexAttribArray(i);
    gl.vertexAttribPointer(i, size, gl.FLOAT, false, STRIDE, offset);
  });
  const set = (cap, on) => on ? gl.enable(cap) : gl.disable(cap);
  for (const p of list) {
    gl.bindFramebuffer(gl.FRAMEBUFFER, targets[+p.depth]);
    gl.useProgram(programs.get(p.vertex + p.fragment));
    set(gl.BLEND, p.blend);
    if (p.blend) {
      gl.blendFuncSeparate(...p.blendFunc);
      gl.blendEquationSeparate(...p.equation);
    }
    gl.colorMask(...[1, 2, 4, 8].map((bit) => (p.mask & bit) !== 0));
    set(gl.DEPTH_TEST, p.depthTest);
    gl.depthMask(p.depthWrite);
    gl.drawArrays(p.shape, 0, 3);
  }
  gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(4));  // waits for them
  const ms = (from, to) => `${(to - from).toFixed(0)} ms`;
  gl.getExtension('WEBGL_lose_context')?.loseContext();
  return `${programs.size} programs in ${ms(fetched, compiled)}, ${list.length} first draws in ${ms(compiled, performance.now())}, after ${ms(began, fetched)}`;
}
