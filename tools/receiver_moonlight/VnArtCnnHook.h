// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QCryptographicHash>
#include <QFile>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

namespace VnUpscale {

class ArtCnnHook final {
public:
    ArtCnnHook() = default;
    ArtCnnHook(const ArtCnnHook&) = delete;
    ArtCnnHook& operator=(const ArtCnnHook&) = delete;

    bool initialize(pl_gpu gpu)
    {
        if (m_Model) {
            return true;
        }
        const auto& glsl = gpu->glsl;
        if (!glsl.compute || glsl.max_group_threads < 192 || glsl.max_group_size[0] < 12 ||
            glsl.max_group_size[1] < 16 || glsl.max_shmem_size < 16128) {
            return false;
        }

        QFile resource(QStringLiteral(":/res/ArtCNN_C4F16.glsl"));
        if (!resource.open(QIODevice::ReadOnly) || resource.size() != 212905) {
            return false;
        }
        const QByteArray model = resource.readAll();
        if (QCryptographicHash::hash(model, QCryptographicHash::Sha256).toHex() !=
            "03d0b3d31cb82c898a94a46663021a3e8f02c5a21d69c5cfdf0208de4bfd453e") {
            return false;
        }
        m_Model = pl_mpv_user_shader_parse(gpu, model.constData(), static_cast<size_t>(model.size()));
        if (!m_Model || !m_Model->hook || !(m_Model->stages & PL_HOOK_LUMA_INPUT)) {
            release();
            return false;
        }
        m_Proxy = *m_Model;
        m_Proxy.priv = this;
        m_Proxy.reset = reset;
        m_Proxy.hook = forward;
        return true;
    }

    bool attach(const pl_gpu_limits& limits, const pl_frame& source, const pl_frame& target,
                pl_render_params& params)
    {
        // Only decoded luma reaches the stock hook. Its working texture doubles in both axes.
        if (!m_Model || m_Disabled || !pl_color_system_is_ycbcr_like(source.repr.sys) || source.num_planes < 2 ||
            source.planes[0].components != 1 || source.planes[0].component_mapping[0] != PL_CHANNEL_Y ||
            !source.planes[0].texture) {
            return false;
        }
        const auto& sourceTex = source.planes[0].texture->params;
        const float width = static_cast<float>(sourceTex.w);
        const float height = static_cast<float>(sourceTex.h);
        const float dstWidth = target.crop.x1 - target.crop.x0;
        const float dstHeight = target.crop.y1 - target.crop.y0;
        const float limit = static_cast<float>(limits.max_tex_2d_dim);
        // Keep the optional neural pass bounded to streams at roughly 720p or smaller.
        if (!(width > 0.0f && height > 0.0f && width * height <= 1280 * 720 &&
              dstWidth > 1.3f * width && dstHeight > 1.3f * height && 2 * width <= limit && 2 * height <= limit)) {
            return false;
        }

        m_Applied = false;
        params.disable_fbos = false;
        params.hooks = &m_ProxyPointer;
        params.num_hooks = 1;
        return true;
    }

    bool applied() const noexcept { return m_Applied; }
    void disable() noexcept { m_Disabled = true; }
    void release()
    {
        if (m_Model) {
            pl_mpv_user_shader_destroy(&m_Model);
        }
    }

private:
    static void reset(void* opaque)
    {
        const auto& self = *static_cast<ArtCnnHook*>(opaque);
        if (self.m_Model->reset) {
            self.m_Model->reset(self.m_Model->priv);
        }
    }

    static pl_hook_res forward(void* opaque, const pl_hook_params* params)
    {
        auto& self = *static_cast<ArtCnnHook*>(opaque);
        const pl_hook_res result = self.m_Model->hook(self.m_Model->priv, params);
        if (!result.failed && params->stage == PL_HOOK_LUMA_INPUT && params->tex && result.output == PL_HOOK_SIG_TEX && result.tex &&
            result.tex->params.w == params->tex->params.w * 2 && result.tex->params.h == params->tex->params.h * 2) {
            self.m_Applied = true;
        }
        return result;
    }

    const pl_hook* m_Model = nullptr;
    pl_hook m_Proxy{};
    const pl_hook* const m_ProxyPointer = &m_Proxy;
    bool m_Applied = false;
    bool m_Disabled = false;
};

} // namespace VnUpscale
