# MuPDF Document & E-Book Decoder (`com.quickview.decoder.mupdf`)

High-speed native document & e-book decoder plugin for QuickView powered by **MuPDF** (AGPL-3.0).

## Supported Formats
- **EPUB** (`.epub`) — Reflowable e-books with dynamic font size, page width, and reading themes
- **PDF** (`.pdf`) — Full PDF 2.0 / CMYK rendering (optional takeover; disable `takeover_pdf` to fall back to Windows.Data.Pdf)
- **XPS** (`.xps`), **MOBI** (`.mobi`), **FB2** (`.fb2`)

## Features
- Zero cold-start overhead (`0 LoadLibrary` until opening a supported document)
- Document-as-Playlist Book Mode integration (never pollutes normal image folder playlists)
- Crisp 120ms debounced Vector ROI re-rasterization when zooming in
- Slim Base-14 build with on-demand Windows system font loading (`msyh`, `simsun`, `Segoe UI`, etc.)
