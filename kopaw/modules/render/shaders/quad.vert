#version 450
// 全屏四边形（三角带 4 顶点，无顶点缓冲）；视频图像保持正立方向。
// Vulkan 正高度 viewport 下 NDC y=-1 映射到 framebuffer 第 0 行（顶部），
// 而 VkImage 的 uv=(0,0) 对应源图像第 0 行（顶部）；因此 uv 必须与 pos 同向。
// （早期误照搬 OpenGL y=-1 ↔ uv.y=1 的约定，导致输出上下颠倒。）
layout(location = 0) out vec2 uv;

void main() {
    vec2 pos = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    uv = pos;
    gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}
