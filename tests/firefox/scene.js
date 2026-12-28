// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Keep WebGL pacing separate from the DOM animation. A single instanced
// draw produces 32 by 18 independently rotating cubes with depth testing.
// Each occupies a 20 by 20 cell, so a center pixel remains covered at
// every angle. Avoid forcing a GPU round trip inside the timed interval.
async function measureWebGL(intervals) {
  const canvas = document.createElement("canvas");
  canvas.width = 640;
  canvas.height = 360;
  const gl = canvas.getContext("webgl2", {alpha: false, antialias: true});
  if (!gl) return null;
  document.getElementById("grid").replaceWith(canvas);
  const program = gl.createProgram();
  function attach(type, source) {
    const shader = gl.createShader(type);
    gl.shaderSource(shader, source);
    gl.compileShader(shader);
    if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS))
      throw new Error(gl.getShaderInfoLog(shader));
    gl.attachShader(program, shader);
    gl.deleteShader(shader);
  }
  attach(gl.VERTEX_SHADER, `#version 300 es
    uniform float angle;
    flat out vec3 color;
    const int quad[6] = int[6](0, 1, 2, 2, 1, 3);
    void main() {
      int face = gl_VertexID / 6;
      int corner = quad[gl_VertexID % 6];
      vec3 p = vec3(corner & 1, corner >> 1, face & 1) * 2.0 - 1.0;
      if (face / 2 == 1) p = p.yzx;
      if (face / 2 == 2) p = p.zxy;
      float a = angle + float(gl_InstanceID) * 0.17;
      mat2 spin = mat2(cos(a), sin(a), -sin(a), cos(a));
      p.xz = spin * p.xz;
      p.yz = spin * p.yz;
      vec2 cell = vec2(gl_InstanceID % 32, gl_InstanceID / 32) + 0.5;
      vec2 xy = (cell + p.xy * 0.26) / vec2(32, 18);
      gl_Position = vec4(xy * 2.0 - 1.0, p.z * 0.5, 1.0);
      color = vec3(0.12 + float(face) * 0.14, 0.64, 0.94);
    }`);
  attach(gl.FRAGMENT_SHADER, `#version 300 es
    precision highp float;
    flat in vec3 color;
    out vec4 pixel;
    void main() { pixel = vec4(color, 1.0); }`);
  gl.linkProgram(program);
  if (!gl.getProgramParameter(program, gl.LINK_STATUS))
    throw new Error(gl.getProgramInfoLog(program));
  gl.useProgram(program);
  gl.enable(gl.DEPTH_TEST);
  const angle = gl.getUniformLocation(program, "angle");
  const samples = await intervals(step => {
    gl.uniform1f(angle, step * 0.035);
    gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
    gl.drawArraysInstanced(gl.TRIANGLES, 0, 36, 32 * 18);
  });
  // Still in the last animation callback, before buffer invalidation.
  const pixel = new Uint8Array(4);
  gl.readPixels(330, 190, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, pixel);
  if (gl.isContextLost() || gl.getError() || pixel[1] < 150 || pixel[2] < 220)
    throw new Error("WebGL scene did not render");
  gl.deleteProgram(program);
  return samples;
}
