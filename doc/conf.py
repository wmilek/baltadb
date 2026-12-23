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

extensions = ['sphinx.ext.intersphinx', 'myst_parser']

# Design documents are Markdown (MyST); allow lone § references etc.
myst_enable_extensions = []
suppress_warnings = ['myst.header', 'myst.xref_missing']

templates_path = ['_templates']
# proposals/sizing and proposals/transactions are harnesses (see their
# READMEs), not doc pages.
exclude_patterns = ['_build_sphinx', '_doxygen', 'proposals/sizing',
                    'proposals/transactions',
                    'Thumbs.db', '.DS_Store']

# -- Options for HTML output -------------------------------------------------
# https://www.sphinx-doc.org/en/master/usage/configuration.html#options-for-html-output

html_theme = 'alabaster'

# Copied verbatim to the site root (not processed as pages).
# googlec9637ddd2795deb9.html is the Google Search Console ownership
# check for https://wmilek.github.io/baltadb/ and must stay published.
html_extra_path = ['_extra']

# -- Options for Intersphinx -------------------------------------------------
# https://www.sphinx-doc.org/en/master/usage/extensions/intersphinx.html

intersphinx_mapping = {'zephyr': ('https://docs.zephyrproject.org/latest/', None)}
