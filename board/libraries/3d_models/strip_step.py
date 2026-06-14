
import re

def strip_step(input_file, output_file, products_to_remove):
    with open(input_file, 'r') as f:
        content = f.read()

    raw_entities = content.split(';')
    entities = {}
    entity_order = []
    header = ""
    footer = ""
    data_started = False
    
    for ent in raw_entities:
        ent = ent.strip()
        if not ent: continue
        if 'DATA' in ent and not data_started:
            header += ent + ';\n'
            data_started = True
            continue
        if not data_started:
            header += ent + ';\n'
            continue
        if 'ENDSEC' in ent:
            footer += ent + ';\n'
            continue
        match = re.match(r'^#(\d+)\s*=\s*(.*)', ent, re.DOTALL)
        if match:
            eid = int(match.group(1))
            body = match.group(2)
            entities[eid] = body
            entity_order.append(eid)
        else:
            header += ent + ';\n'

    references = {}
    for eid, body in entities.items():
        references[eid] = [int(r) for r in re.findall(r'#(\d+)', body)]

    referenced_by = {}
    for eid, refs in references.items():
        for r in refs:
            if r not in referenced_by: referenced_by[r] = set()
            referenced_by[r].add(eid)

    to_remove = set()
    
    # 1. Identify product-related entities
    for eid, body in entities.items():
        for prod_name in products_to_remove:
            if f"'{prod_name}'" in body:
                to_remove.add(eid)

    # 2. Bridge removal: If it's a bridge and it points to a removed item, it's removed.
    bridge_types = ["NEXT_ASSEMBLY_USAGE_OCCURRENCE", "STYLED_ITEM", 
                    "PROPERTY_DEFINITION", "SHAPE_DEFINITION_REPRESENTATION", 
                    "PRODUCT_DEFINITION_FORMATION", "PRODUCT_DEFINITION_SHAPE",
                    "SHAPE_REPRESENTATION_RELATIONSHIP", "REPRESENTATION_RELATIONSHIP",
                    "CONTEXT_DEPENDENT_OVER_RIDING_STYLED_ITEM",
                    "MAPPED_ITEM", "REPRESENTATION_MAP", "PRODUCT_RELATED_PRODUCT_CATEGORY"]
    
    changed = True
    while changed:
        changed = False
        for eid in entity_order:
            if eid in to_remove: continue
            if any(x in entities[eid] for x in bridge_types):
                if any(r in to_remove for r in references[eid]):
                    to_remove.add(eid)
                    changed = True

    # 3. Descendant removal: A child is removed if ALL its parents are removed.
    changed = True
    while changed:
        changed = False
        for eid in entity_order:
            if eid in to_remove: continue
            if "REPRESENTATION_CONTEXT" in entities[eid]: continue
            
            parents = referenced_by.get(eid, set())
            if parents and all(p in to_remove for p in parents):
                to_remove.add(eid)
                changed = True

    print(f"Total entities to remove: {len(to_remove)}")
    
    with open(output_file, 'w') as f:
        f.write(header)
        for eid in entity_order:
            if eid not in to_remove:
                f.write(f"#{eid}={entities[eid]};\n")
        f.write(footer)

strip_step('seeduino.step', 'seeduino_stripped.step', ['left letters', 'right letters'])
