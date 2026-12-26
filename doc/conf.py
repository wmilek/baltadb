# Configuration file for the Sphinx documentation builder.
#
# For the full list of built-in configuration values, see the documentation:
# https://www.sphinx-doc.org/en/master/usage/configuration.html

# -- Project information -----------------------------------------------------
# https://www.sphinx-doc.org/en/master/usage/configuration.html#project-information

project = 'BaltaDB'
copyright = '2026, BaltaDB contributors'
author = 'BaltaDB contributors'
release = '1.0.0'

# -- General configuration ---------------------------------------------------
# https://www.sphinx-doc.org/en/master/usage/configuration.html#general-configuration

extensions = ['myst_parser', 'sphinx_sitemap']

# Design documents are Markdown (MyST).
myst_enable_extensions = []
# Anchors for headings down to ###, so a page can link to "§4.1" of another.
myst_heading_anchors = 3

# Unlabelled code blocks are mostly ASCII diagrams and pseudocode: don't let
# the default (Python) lexer colour them.
highlight_language = 'none'

# proposals/sizing is a measurement harness (see its README), not a doc page.
exclude_patterns = ['_build_sphinx', '_doxygen', 'proposals/sizing',
                    'Thumbs.db', '.DS_Store']

# -- Options for HTML output -------------------------------------------------
# https://www.sphinx-doc.org/en/master/usage/configuration.html#options-for-html-output

html_theme = 'alabaster'
html_static_path = ['_static']
html_logo = '_static/logo/armadillo.svg'
html_favicon = '_static/logo/armadillo.svg'

# Copied verbatim to the site root (not processed as pages).
# googlec9637ddd2795deb9.html is the Google Search Console ownership
# check for https://wmilek.github.io/baltadb/ and must stay published.
html_extra_path = ['_extra']

# sitemap.xml for search engines (sphinx-sitemap), submitted in Search
# Console as https://wmilek.github.io/baltadb/sitemap.xml. One language, one
# version: page URLs are the base URL plus the page path. A robots.txt would
# only count at the host root, which a project site does not own.
html_baseurl = 'https://wmilek.github.io/baltadb/'
sitemap_url_scheme = '{link}'
sitemap_excludes = ['search.html', 'genindex.html']

# Search Console keeps reporting the github.io sitemap.xml as unreadable
# although it is valid and Google's live URL test fetches it. Others with
# the same problem got through with a renamed copy or a plain-text sitemap,
# so the build also publishes the same page list as sitemap-docs.xml (an
# identical copy) and sitemap.txt (one URL per line). Each is submitted in
# Search Console separately; drop the ones that turn out not to be needed.


def _publish_sitemap_variants(app, exception):
    if exception is not None or app.builder.format != 'html':
        return

    import shutil
    import xml.etree.ElementTree as ET
    from pathlib import Path

    outdir = Path(app.outdir)
    sitemap = outdir / app.config.sitemap_filename
    if not sitemap.exists():
        return

    shutil.copyfile(sitemap, outdir / 'sitemap-docs.xml')

    ns = {'s': 'http://www.sitemaps.org/schemas/sitemap/0.9'}
    urls = [loc.text.strip()
            for loc in ET.parse(sitemap).getroot().findall('s:url/s:loc', ns)]
    (outdir / 'sitemap.txt').write_text(''.join(u + '\n' for u in urls),
                                        encoding='utf-8')


def setup(app):
    # After sphinx-sitemap's own build-finished handler (default priority
    # 500), which writes sitemap.xml.
    app.connect('build-finished', _publish_sitemap_variants, priority=900)
