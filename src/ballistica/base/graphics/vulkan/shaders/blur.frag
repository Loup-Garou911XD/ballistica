// Released under the MIT License. See LICENSE for details.

#version 450

layout(set = 0, binding = 0) uniform sampler2D color_tex;

layout(location = 0) in vec4 v_uv12;
layout(location = 1) in vec4 v_uv34;
layout(location = 2) in vec4 v_uv56;
layout(location = 3) in vec4 v_uv78;

layout(location = 0) out vec4 out_color;

void main() {
  out_color = 0.125
              * (texture(color_tex, v_uv12.xy) + texture(color_tex, v_uv12.zw)
                 + texture(color_tex, v_uv34.xy) + texture(color_tex, v_uv34.zw)
                 + texture(color_tex, v_uv56.xy) + texture(color_tex, v_uv56.zw)
                 + texture(color_tex, v_uv78.xy)
                 + texture(color_tex, v_uv78.zw));
}
