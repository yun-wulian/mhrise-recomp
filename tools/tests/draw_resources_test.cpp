#include "nnsdk/nvn/draw_resources.h"

#include <cstdio>
#include <iterator>

using namespace nvnshader;

static bool check(Stage stage, uint32_t storage_base) {
    Translated shader{};
    shader.stage = stage;
    auto add = [&](Resource::Kind kind, uint32_t bank, uint32_t offset, uint32_t set = 0, bool written = false) {
        Resource r{};
        r.kind = kind;
        r.cbuf_index = bank;
        r.cbuf_offset = offset;
        r.set = set;
        r.is_written = written;
        shader.resources.push_back(r);
    };
    add(Resource::Texture, 2, 0x168);
    add(Resource::StorageBuffer, 0, storage_base + 0xff);
    add(Resource::Texture, 3, 0, kBindlessSet);
    add(Resource::Image, 2, 0x120);
    add(Resource::UniformBuffer, 0, 0);
    add(Resource::StorageBuffer, 0, storage_base - 1);
    add(Resource::TextureBuffer, 2, 0x168);
    add(Resource::StorageBuffer, 0, storage_base + 0x100);
    add(Resource::StorageBuffer, 1, storage_base);
    add(Resource::StorageBuffer, 0, storage_base);
    const nvn::DrawResources plan(shader);
    if (plan.writes_storage || plan.images != std::vector<size_t>{0, 3}) return false;
    const size_t indices[] = {1, 4, 5, 7, 8, 9};
    const int slots[] = {15, -1, -1, -1, -1, 0};
    if (plan.buffers.size() != std::size(indices)) return false;
    for (size_t i = 0; i < plan.buffers.size(); ++i)
        if (plan.buffers[i].index != indices[i] || plan.buffers[i].storage_slot != slots[i]) return false;
    if (plan.storage.size() != 2 || plan.storage[0].slot != 15 || plan.storage[0].written ||
        plan.storage[1].slot != 0 || plan.storage[1].written) return false;

    // A read and a write to the same slot must both survive, in reflection order.
    add(Resource::StorageBuffer, 0, storage_base + 0xf0, 0, true);
    const nvn::DrawResources with_writer(shader);
    if (!with_writer.writes_storage || with_writer.storage.size() != 3 ||
        with_writer.storage.back().slot != 15 || !with_writer.storage.back().written) return false;
    shader.resources.clear();
    add(Resource::Image, 0, 0, kBindlessSet, true);
    const nvn::DrawResources indirect_image(shader);
    if (!indirect_image.writes_storage || !indirect_image.images.empty()) return false;
    shader.resources.clear();
    add(Resource::ImageBuffer, 0, 0);
    const nvn::DrawResources texel_buffer(shader);
    return texel_buffer.writes_storage && texel_buffer.images.empty() && texel_buffer.buffers.empty();
}

int main() {
    const nvn::DrawResources empty(Translated{});
    if (empty.writes_storage || !empty.images.empty() || !empty.buffers.empty() || !empty.storage.empty() ||
        !check(Stage::Vertex, 0x110) || !check(Stage::TessControl, 0x210) ||
        !check(Stage::TessEval, 0x310) || !check(Stage::Geometry, 0x410) || !check(Stage::Fragment, 0x510)) {
        std::fputs("Draw resource classification mismatch\n", stderr);
        return 1;
    }
    return 0;
}
