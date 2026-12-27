// Copyright 2026 StevensND / nfsmw-nx contributors, Bánh Mì
// SPDX-License-Identifier: GPL-3.0-or-later
//
// On-Switch LSFG shader preparer: Lossless.dll (<=3.2.2 SPIR-V or 3.3.0+ DXBC)
// -> lsfg_dxbc -> lsfg::translate (SPIRV-Cross) -> uam (GLSL 450 -> .dksh)
// -> lsfg::cache::Contents ready for lsfg::cache::write().
//
// MUST run on a single dedicated thread with an 8 MB stack (uam / Mesa rule).
#include <lsfg/common/prepare.hpp>

#include "lsfg_dxbc.hpp"

#include <lsfg/common/cache_format.hpp>
#include <lsfg/common/dksh.hpp>
#include <lsfg/common/pe_resources.hpp>
#include <lsfg/common/sha256.hpp>
#include <lsfg/common/shader_set.hpp>
#include <lsfg/common/spirv_module.hpp>
#include <lsfg/common/translate.hpp>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern bool Jc2Deko3DCompileCompute(const std::string& glsl,
                                    std::vector<uint8_t>& out_dksh,
                                    std::string& out_log);

namespace {
void lsfg_log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::fflush(stdout);
}
}  // namespace
#define debugPrintf lsfg_log

namespace lsfg::dksh {

bool compiler_available() noexcept {
    return true;
}

ErrorCode compile(const std::string_view glsl, Blob& out) {
    out = Blob{};
    std::string src(glsl);
    std::vector<uint8_t> dksh;
    std::string log;
    const bool ok = Jc2Deko3DCompileCompute(src, dksh, log);
    out.log = std::move(log);
    if (!ok || dksh.empty()) {
        return ErrorCode::shader_compile_failed;
    }
    if (const ErrorCode rc = validate(dksh, out.program); !succeeded(rc)) {
        return rc;
    }
    out.bytes = std::move(dksh);
    return ErrorCode::ok;
}

}  // namespace lsfg::dksh

namespace lsfg::prepare {
namespace {

cache::Revision make_revision(const std::string_view tag) noexcept {
    cache::Revision rev{};
    const std::size_t n = std::min(tag.size(), rev.size());
    std::memcpy(rev.data(), tag.data(), n);
    return rev;
}

}  // namespace

std::string directory_for(const std::string_view root, const Result& result) {
    return cache::directory_for(root, result.key);
}

ErrorCode run(
    const std::span<const std::uint8_t> image,
    const Options& options,
    Result& out,
    const Progress& progress) {
    out = Result{};

    if (image.empty()) {
        return ErrorCode::invalid_argument;
    }

    // 1. Normalize Lossless.dll: pass <=3.2.2 SPIR-V through, translate 3.3.0+ DXBC.
    std::vector<std::uint8_t> pe_buf;
    std::string dxbc_err;
    if (!lsfg_dxbc::with_spirv(image, pe_buf, dxbc_err)) {
        debugPrintf("[lsfg] dxbc error: %s\n", dxbc_err.c_str());
        return ErrorCode::shader_set_unknown;
    }

    const std::span<const std::uint8_t> pe_view(pe_buf.data(), pe_buf.size());

    // 2. Parse PE RCDATA resources and identify LSFG shader blocks.
    pe::ResourceTable table;
    if (const ErrorCode rc = pe::enumerate_resources(pe_view, table); !succeeded(rc)) {
        debugPrintf("[lsfg] pe enumerate failed: %s\n", std::string(error_name(rc)).c_str());
        return rc;
    }

    if (const ErrorCode rc = shaders::identify(pe_view, table.resources, out.set); !succeeded(rc)) {
        debugPrintf("[lsfg] shader set identify failed: %s\n", std::string(error_name(rc)).c_str());
        return rc;
    }

    std::vector<shaders::ModuleRequest> requests;
    if (const ErrorCode rc = shaders::required_modules(
            out.set, options.precision, options.graph.performance, requests);
        !succeeded(rc)) {
        debugPrintf("[lsfg] required_modules failed: %s\n", std::string(error_name(rc)).c_str());
        return rc;
    }

    if (const ErrorCode rc = graph::build(options.graph, out.contents.graph); !succeeded(rc)) {
        debugPrintf("[lsfg] graph build failed: %s\n", std::string(error_name(rc)).c_str());
        return rc;
    }

    out.dll_hash = sha256(image);
    out.key = cache::cache_key(cache::CacheKeyInputs{
        .dll_bytes = image,
        .extractor_version = cache::extractor_version,
        .spirv_cross_revision = "spirv-cross-nfsmw",
        .uam_revision = "uam-1.1.0",
        .translation_options = options.translation.glsl_version,
        .graph_options = cache::pack_options(
            options.precision == shaders::Precision::low ? cache::Precision::low : cache::Precision::high,
            options.graph),
        .backend_abi_version = cache::backend_abi_version,
    });

    out.modules.reserve(requests.size());
    out.reports.reserve(requests.size());
    out.contents.passes.reserve(requests.size());

    // 3. Compile every unique compute module via SPIRV-Cross -> Deko3D uam thread.
    std::uint32_t total_slots = 0;

    for (std::size_t i = 0; i < requests.size(); ++i) {
        const shaders::ModuleRequest& req = requests[i];

        const pe::Resource* res_ptr = nullptr;
        for (const pe::Resource& r : table.resources) {
            if (r.type == pe::resource_type_rcdata && r.id == req.resource_id) {
                res_ptr = &r;
                break;
            }
        }
        if (!res_ptr) {
            debugPrintf("[lsfg] missing RCDATA resource %u (%.*s)\n",
                        req.resource_id, static_cast<int>(req.name.size()), req.name.data());
            return ErrorCode::shader_set_unknown;
        }

        const std::span<const std::uint8_t> spv_bytes = pe::resource_data(pe_view, *res_ptr);

        spirv::Inventory inv;
        if (const ErrorCode rc = spirv::inspect_bytes(spv_bytes, inv); !succeeded(rc)) {
            debugPrintf("[lsfg] spirv inspect failed for %.*s (rc=%s)\n",
                        static_cast<int>(req.name.size()), req.name.data(),
                        std::string(error_name(rc)).c_str());
            return rc;
        }
        const spirv::DescriptorCounts counts = spirv::count_descriptors(inv);

        translate::Module translated;
        if (const ErrorCode rc = translate::to_glsl(spv_bytes, options.translation, translated);
            !succeeded(rc)) {
            debugPrintf("[lsfg] SPIRV->GLSL failed for %.*s (id=%u rc=%s)\n",
                        static_cast<int>(req.name.size()), req.name.data(),
                        req.resource_id, std::string(error_name(rc)).c_str());
            return rc;
        }

        dksh::Blob blob;
        if (const ErrorCode rc = dksh::compile(translated.glsl, blob); !succeeded(rc)) {
            debugPrintf("[lsfg] uam compile failed for %.*s (id=%u blk=%u rc=%s)\n[lsfg] uam log: %.512s\n",
                        static_cast<int>(req.name.size()), req.name.data(),
                        req.resource_id, req.block_index,
                        std::string(error_name(rc)).c_str(),
                        blob.log.c_str());
            return rc;
        }

        std::vector<cache::SlotEntry> slots;
        slots.reserve(translated.slots.size());
        for (const translate::SlotAssignment& s : translated.slots) {
            cache::SlotEntry se{};
            se.slot = static_cast<std::uint8_t>(s.slot);
            switch (s.kind) {
            case translate::SlotKind::uniform_buffer:
                se.kind = static_cast<std::uint8_t>(cache::SlotKind::uniform_buffer);
                se.ordinal = static_cast<std::uint8_t>(
                    s.spirv_binding >= shaders::binding_base_uniform_buffer
                        ? s.spirv_binding - shaders::binding_base_uniform_buffer
                        : s.spirv_binding);
                se.sampler_ordinal = 0u;
                break;
            case translate::SlotKind::texture:
                se.kind = static_cast<std::uint8_t>(cache::SlotKind::texture);
                se.ordinal = static_cast<std::uint8_t>(
                    s.spirv_binding >= shaders::binding_base_image
                        ? s.spirv_binding - shaders::binding_base_image
                        : s.spirv_binding);
                if (s.uses_dummy_sampler) {
                    se.sampler_ordinal = cache::introduced_sampler;
                } else {
                    se.sampler_ordinal = static_cast<std::uint8_t>(
                        s.spirv_sampler_binding >= shaders::binding_base_sampler
                            ? s.spirv_sampler_binding - shaders::binding_base_sampler
                            : s.spirv_sampler_binding);
                }
                break;
            case translate::SlotKind::storage_image:
                se.kind = static_cast<std::uint8_t>(cache::SlotKind::storage_image);
                se.ordinal = static_cast<std::uint8_t>(
                    s.spirv_binding >= shaders::binding_base_storage_image
                        ? s.spirv_binding - shaders::binding_base_storage_image
                        : s.spirv_binding);
                se.sampler_ordinal = 0u;
                break;
            }
            slots.push_back(se);
        }

        cache::PassEntry entry{};
        entry.resource_id = req.resource_id;
        entry.block_index = req.block_index;
        entry.dksh_size = static_cast<std::uint32_t>(blob.bytes.size());
        entry.scratch_memory_bytes = blob.program.per_warp_scratch_bytes;
        entry.dksh_hash = sha256(blob.bytes);
        entry.workgroup_x = static_cast<std::uint16_t>(blob.program.block_dim_x);
        entry.workgroup_y = static_cast<std::uint16_t>(blob.program.block_dim_y);
        entry.workgroup_z = static_cast<std::uint16_t>(blob.program.block_dim_z);
        entry.image_count = counts.separate_images;
        entry.storage_image_count = counts.storage_images;
        entry.sampler_count = counts.samplers;
        entry.uniform_buffer_count = counts.uniform_buffers;
        entry.texture_slot_count = translated.texture_count;
        entry.slot_first = total_slots;
        entry.slot_count = static_cast<std::uint32_t>(slots.size());
        entry.register_count = blob.program.gprs;
        entry.shared_memory_bytes = blob.program.shared_memory_bytes;

        total_slots += entry.slot_count;

        ModuleReport report{};
        report.name = std::string(req.name);
        report.resource_id = req.resource_id;
        report.block_index = req.block_index;
        report.spirv_bytes = spv_bytes.size();
        report.glsl_bytes = translated.glsl.size();
        report.dksh_bytes = blob.bytes.size();
        report.registers = blob.program.gprs;
        report.scratch_bytes = blob.program.per_warp_scratch_bytes;
        report.shared_memory_bytes = blob.program.shared_memory_bytes;
        report.needed_introduced_sampler = translated.needed_dummy_sampler;
        report.storage_images_formatted = translated.patch.images_formatted;
        if (options.keep_glsl) report.glsl = std::move(translated.glsl);

        out.modules.push_back(std::move(blob.bytes));
        const std::vector<std::uint8_t>& stored = out.modules.back();
        out.contents.passes.push_back(cache::PassInput{
            .entry = entry,
            .slots = std::move(slots),
            .dksh = std::span<const std::uint8_t>(stored.data(), stored.size()),
        });
        out.reports.push_back(std::move(report));

        if (progress) {
            progress(out.reports.back());
        }
    }

    // 4. Populate and validate ManifestHeader.
    cache::initialize(out.contents.header);
    out.contents.header.dll_hash = out.dll_hash;
    out.contents.header.dll_size = static_cast<std::uint64_t>(image.size());
    out.contents.header.spirv_cross_revision = make_revision("spirv-cross-nfsmw");
    out.contents.header.uam_revision = make_revision("uam-1.1.0");
    out.contents.header.translation_options = options.translation.glsl_version;
    out.contents.header.shader_first_resource_id = out.set.first_resource_id;
    out.contents.header.shader_block_size = out.set.block_size;
    out.contents.header.shader_precision = static_cast<std::uint32_t>(
        options.precision == shaders::Precision::low ? cache::Precision::low : cache::Precision::high);
    out.contents.header.options = cache::pack_options(
        options.precision == shaders::Precision::low ? cache::Precision::low : cache::Precision::high,
        options.graph);
    out.contents.header.pass_count = static_cast<std::uint32_t>(out.contents.passes.size());
    out.contents.header.slot_count = total_slots;
    cache::describe(out.contents.header, out.contents.graph);

    std::vector<cache::PassEntry> pass_entries;
    std::vector<cache::SlotEntry> flat_slots;
    pass_entries.reserve(out.contents.passes.size());
    flat_slots.reserve(total_slots);
    for (const auto& p : out.contents.passes) {
        auto pe = p.entry;
        pe.slot_first = static_cast<std::uint32_t>(flat_slots.size());
        pass_entries.push_back(pe);
        flat_slots.insert(flat_slots.end(), p.slots.begin(), p.slots.end());
    }
    if (const ErrorCode rc = cache::validate(
            out.contents.header, pass_entries, flat_slots, out.contents.graph);
        !succeeded(rc)) {
        debugPrintf("[lsfg] manifest validate failed: %s\n", std::string(error_name(rc)).c_str());
        return rc;
    }

    return ErrorCode::ok;
}

}  // namespace lsfg::prepare
