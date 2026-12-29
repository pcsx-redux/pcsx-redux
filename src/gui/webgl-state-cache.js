// Answers from a copy, on this side, the WebGL queries that would otherwise wait for the GPU.
//
// Most of WebGL is queued: a call returns before the browser's GPU process has seen it. A query
// for state the browser keeps no copy of is the exception. It stops the page until everything
// queued so far has been executed. Dear ImGui's OpenGL backend saves and restores the GL state
// around every frame it draws, which makes eight such queries, and the shader editor reads
// ImGui's projection matrix back once per frame.
//
// So the calls that set those few values also record them, and the queries read the record. This
// sits on the context rather than in the C++ code so that everything drawing into it is covered,
// SDL, thorvg and emscripten included. Setters are assumed valid: one WebGL would reject is still
// recorded. ES3 has no other way to change this state.
{
  const cacheState = (gl) => {
    const record = (name, after) => {
      const real = gl[name];
      gl[name] = function (...args) {
        const result = real.apply(gl, args);
        after(args, result);
        return result;
      };
    };

    const state = new Map();
    const queries = [
      gl.SCISSOR_BOX, gl.BLEND_SRC_RGB, gl.BLEND_DST_RGB, gl.BLEND_SRC_ALPHA, gl.BLEND_DST_ALPHA,
      gl.BLEND_EQUATION_RGB, gl.BLEND_EQUATION_ALPHA,
    ];
    for (const query of queries) state.set(query, gl.getParameter(query));
    const setBlend = (srcRGB, dstRGB, srcAlpha, dstAlpha) => {
      state.set(gl.BLEND_SRC_RGB, srcRGB);
      state.set(gl.BLEND_DST_RGB, dstRGB);
      state.set(gl.BLEND_SRC_ALPHA, srcAlpha);
      state.set(gl.BLEND_DST_ALPHA, dstAlpha);
    };
    const setEquation = (rgb, alpha) => {
      state.set(gl.BLEND_EQUATION_RGB, rgb);
      state.set(gl.BLEND_EQUATION_ALPHA, alpha);
    };
    record('scissor', (box) => state.set(gl.SCISSOR_BOX, new Int32Array(box)));
    record('blendFunc', ([src, dst]) => setBlend(src, dst, src, dst));
    record('blendFuncSeparate', (func) => setBlend(...func));
    record('blendEquation', ([mode]) => setEquation(mode, mode));
    record('blendEquationSeparate', (modes) => setEquation(...modes));
    const getParameter = gl.getParameter;
    gl.getParameter = (query) => state.has(query) ? state.get(query) : getParameter.call(gl, query);

    // A program stays one until it is deleted.
    const programs = new WeakSet();
    record('createProgram', (args, program) => { if (program) programs.add(program); });
    record('deleteProgram', ([program]) => { if (program) programs.delete(program); });
    const isProgram = gl.isProgram;
    gl.isProgram = (program) => programs.has(program) || isProgram.call(gl, program);

    // Only single matrices, which is what a projection is. Linking a program again hands out new
    // locations, so a value never outlives the program it was set in.
    let matrices = new WeakMap();
    record('uniformMatrix4fv', ([location, transpose, data, offset = 0, length = data.length - offset]) => {
      if (!location) return;
      if (length != 16) {
        // An array, whose other elements have locations of their own.
        matrices = new WeakMap();
      } else if (transpose) {
        matrices.delete(location);
      } else {
        matrices.set(location, new Float32Array(data.slice(offset, offset + 16)));
      }
    });
    const getUniform = gl.getUniform;
    gl.getUniform = (program, location) => matrices.get(location) || getUniform.call(gl, program, location);
  };

  const canvas = Module['canvas'];
  if (canvas) {
    const getContext = canvas.getContext;
    let cached = null;
    canvas.getContext = function (type, ...rest) {
      const gl = getContext.call(this, type, ...rest);
      if (gl && type == 'webgl2' && gl !== cached) {
        cached = gl;
        cacheState(gl);
      }
      return gl;
    };
  }
}
