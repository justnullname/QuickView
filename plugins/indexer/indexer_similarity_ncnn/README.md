# QuickView Similarity & Semantic Indexer Plugin (`com.quickview.indexer.similarity_ncnn`)

A QVX v3 `QVX_IFACE_INDEXER` plugin providing zero-inference viewer lookups (`< 0.1 ms`) backed by SQLite WAL, multi-tier perceptual/color descriptors, and NCNN Vulkan neural embeddings.

## Capabilities
- **Exact & Cross-Format Duplicate Detection**: Fast file hash (`L0`) + visual embeddings (`L2`) detect byte-identical copies and recompressed/reformatted downloads (JPEG/WebP/PNG).
- **Edited Variant Matching & Color-Variant Toggle**: Detects watermarks, resizes, and crops while storing `visual_score` and `color_score` separately so users can toggle color-variant matching without rescanning.
- **Semantic Similarity Search**: Uses Meta DINOv2-ViT-S/14 (or Meta SSCD ResNet50 for strict copy detection) converted to NCNN FP16.
- **Crash-Safe Incremental Background Indexing**: Runs inside QuickView's headless `--indexer-worker` with atomic batch commits, rename/move hash reuse, poison-file circuit breaker, and cloud placeholder protection.
