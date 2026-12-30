// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Renderer/texture_streamer.h>
#include <Engine/Utils/texture_loader.h>

namespace tour {
smvk::Holder<smvk::TextureHandle> UploadDecodedTail(smvk::ResourceManager& ctx,
                                                    TextureStreamer* streamer,
                                                    const smvk::KtxTailJob& job,
                                                    const smvk::ImageCreateInfo& imageCI,
                                                    TextureStreamer::InitialCaps caps,
                                                    ktxTexture2* ktxTex);
} // namespace tour
