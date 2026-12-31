def can_build(env, platform):
    # Editor builds only: the RAH module never appears in export templates.
    env.module_add_dependencies("rah", ["enet", "multiplayer"])
    return env.editor_build


def configure(env):
    pass


def get_doc_classes():
    return [
        "RAHRegistry",
    ]


def get_doc_path():
    return "doc_classes"
