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

# The site opens on a landing page, _templates/landing.html, a complete HTML
# page of its own that is built as index.html. The documentation starts at
# documentation.html.
root_doc = 'documentation'
templates_path = ['_templates']
html_additional_pages = {'index': 'landing.html'}

# proposals/sizing is a measurement harness (see its README), not a doc page.
exclude_patterns = ['_build_sphinx', '_doxygen', 'proposals/sizing',
                    'Thumbs.db', '.DS_Store']

# -- Options for HTML output -------------------------------------------------
# https://www.sphinx-doc.org/en/master/usage/configuration.html#options-for-html-output

html_theme = 'alabaster'
# The way back from the documentation to the landing page.
html_theme_options = {
    'extra_nav_links': {'BaltaDB home page': 'https://wmilek.github.io/baltadb/'},
}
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
#
# Each page in sitemap.xml also gets a <lastmod>, so crawlers fetch again
# only what changed: the date of the last commit on main's first-parent line
# that changed the page's source, i.e. when the change reached the site.
# (sphinx-last-updated-by-git is not used: it reads `git log -m`, which
# credits a merge commit with everything merged in, so with merge-commit PRs
# a page is dated by an unrelated merge.) It needs the history: the docs
# workflow checks out with fetch-depth 0. A shallow clone gets no dates.


def _git_lastmod(srcdir, source):
    import os
    import subprocess

    try:
        out = subprocess.run(
            ['git', 'log', '-1', '--first-parent', '--format=%cd',
             '--date=format-local:%Y-%m-%dT%H:%M:%SZ', '--', source],
            cwd=srcdir, capture_output=True, text=True, check=True,
            env={**os.environ, 'TZ': 'UTC'}).stdout
    except (OSError, subprocess.CalledProcessError):
        return None
    return out.strip() or None


def _is_shallow(srcdir):
    import subprocess

    try:
        out = subprocess.run(['git', 'rev-parse', '--is-shallow-repository'],
                             cwd=srcdir, capture_output=True, text=True,
                             check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return True
    return out.strip() != 'false'


def _add_lastmod(app, sitemap):
    import os
    import xml.etree.ElementTree as ET
    from sphinx.util import logging

    log = logging.getLogger(__name__)
    if _is_shallow(app.srcdir):
        log.info('sitemap: shallow or no git clone, no <lastmod> dates')
        return

    ns = 'http://www.sitemaps.org/schemas/sitemap/0.9'
    ET.register_namespace('', ns)
    base = app.config.html_baseurl
    source = {base + app.builder.get_target_uri(d): app.env.doc2path(d)
              for d in app.env.found_docs}
    # The landing page is a template, not one of the found documents.
    source[base + app.builder.get_target_uri('index')] = \
        os.path.join(app.srcdir, '_templates', 'landing.html')

    tree = ET.parse(sitemap)
    for url in tree.getroot().findall(f'{{{ns}}}url'):
        loc = url.find(f'{{{ns}}}loc').text.strip()
        date = source.get(loc) and _git_lastmod(app.srcdir, source[loc])
        if date:
            ET.SubElement(url, f'{{{ns}}}lastmod').text = date
    tree.write(sitemap, encoding='utf-8', xml_declaration=True)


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

    _add_lastmod(app, sitemap)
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
