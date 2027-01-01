"""Real RV32 objects -> firmware packer -> matching manifest + page catalog."""
import json
import pathlib
import subprocess
import sys
import tempfile

root, cross, cc = pathlib.Path(sys.argv[1]), sys.argv[2], sys.argv[3]
prefix = cross.removesuffix("gcc")
components = root / "firmware/components"

def run(*args, cwd=None):
    subprocess.run(args, cwd=cwd, check=True)

with tempfile.TemporaryDirectory() as temp:
    work = pathlib.Path(temp)
    # IDs deliberately differ from the final page IDs; two export versions
    # share page 1. Page 2 is an explicitly declared cross-page dependency.
    layout = [(71, 100, 1, 0, "parent", 'extern int child(int); int parent(int a){return child(a)+1;}', [{"id": 201, "version": 7}]),
              (72, 101, 3, 0, "sibling", "int sibling(int a){return a+1;}", []),
              (91, 201, 7, 1, "child", "int child(int a){return a+7;}", [])]
    spec = {"abi": 1, "units": []}
    for uid, fid, version, page, symbol, code, deps in layout:
        (work / (symbol + ".c")).write_text(code)
        run(cross,"-c","-Os","-mno-relax","-fno-pic","-fno-asynchronous-unwind-tables",
            "-march=rv32imac_zicsr_zifencei","-mabi=ilp32",symbol+".c","-o",symbol+".o",cwd=work)
        spec["units"].append(dict(id=uid, provider=1, version=version, page=page, file=symbol+".o",
                                  functions=[dict(id=fid,symbol=symbol,depends=deps)]))
    (work/"spec.json").write_text(json.dumps(spec))
    (work/"check.c").write_text(r'''#include "willos/wcode/pages.h"
#include <assert.h>
#include <string.h>
extern const will_code_manifest_t will_pages;
extern const will_code_catalog_t will_pages_catalog;
int main(void) {
    uintptr_t pc;
    assert(!will_wcode_manifest_validate(&will_pages));
    assert(!will_wcode_catalog_validate(&will_pages_catalog));
    assert(!will_wcode_resolve(&will_pages,100,1,&pc));
    const will_code_page_t *entry=will_wcode_lookup(&will_pages,pc);
    assert(entry && entry->unit.id==1 && entry->unit.version==3);
    size_t n=0; const will_code_unit_t *units[2];
    assert(!will_wcode_closure(&will_pages_catalog,100,entry->unit.version,1,units,2,&n));
    assert(n==2 && units[0]->id==2 && units[0]->version==7 && units[1]->id==1);
    assert(!memcmp(units[0]->build_id,units[1]->build_id,16));
    return 0;
}''')
    for geometry in (16384,65536):
        out=work/str(geometry)
        run(sys.executable, str(root/"tools/willpack/pages.py"),str(work/"spec.json"),str(out),
            "--page-size",str(geometry),"--prefix",prefix,"--provider-c","1")
        assert "will_footer_manifest" not in (out/"provider-1.h").read_text()
        run(cc,"-std=gnu11","-Wall","-Wextra","-Werror",*(["-DWILL_WCODE_MMU16_TEST"] if geometry==16384 else []),
            "-I"+str(components/"will_common/include"),"-I"+str(components/"will_wcode/include"),
            str(components/"will_wcode/src/catalog.c"),str(components/"will_wcode/src/pages.c"),str(components/"will_wcode/src/footer.c"),
            str(out/"pages.c"),str(work/"check.c"),"-lcrypto","-o",str(out/"check"))
        run(str(out/"check"))

    production=work/"default"
    run(sys.executable,str(root/"tools/willpack/pages.py"),str(work/"spec.json"),str(production),"--prefix",prefix,"--provider-c","1")
    assert json.loads((production/"layout.json").read_text())["page_size"]==16384
    assert (production/"pages.c").read_bytes()==(work/"16384"/"pages.c").read_bytes()
    # A receiver without provider_c still rejects a wrong-size manifest at compile time.
    mismatch=subprocess.run([cc,"-std=gnu11","-I"+str(components/"will_common/include"),"-I"+str(components/"will_wcode/include"),"-fsyntax-only",str(production/"pages.c")],capture_output=True)
    assert mismatch.returncode and b"packed manifest geometry" in mismatch.stderr

    # Footer packs retain the same executable geometry and distinct hash
    # domains, and bind the page manifest to the callable Catalog generation.
    footer_check=work/"footer_check.c"
    footer_check.write_text(r'''#include "willos/wcode/pages.h"
#include <assert.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>
extern const will_code_manifest_t will_pages;
extern const will_code_catalog_t will_pages_catalog;
int main(int argc,char**argv) {
    assert(argc==2&&will_pages.count==1&&will_pages_catalog.unit_count==1);
    const will_code_unit_t *page=&will_pages.pages[0].unit,*catalog=&will_pages_catalog.units[0];
    uint8_t digest[32],zero_id[16]={0},image[16384]={0};
    assert(page->byte_size==16252&&catalog->byte_size==16252);
    assert(memcmp(page->build_id,zero_id,16)&&!memcmp(page->build_id,catalog->build_id,16));
    FILE *f=fopen(argv[1],"rb");assert(f&&fread(image,1,16252,f)==16252&&fgetc(f)==EOF);fclose(f);
    assert(SHA256(image,16252,digest)&&!memcmp(digest,catalog->sha256,32));
    assert(SHA256(image,sizeof image,digest)&&!memcmp(digest,page->sha256,32));
    assert(memcmp(page->sha256,catalog->sha256,32));
    return 0;
}''')
    footer_spec={"abi":1,"units":[dict(id=9,provider=1,version=2,page=0,file="large.o",
        functions=[dict(id=300,symbol="large",depends=[])])]}
    (work/"footer_spec.json").write_text(json.dumps(footer_spec))
    pack=[sys.executable,str(root/"tools/willpack/pages.py"),str(work/"footer_spec.json")]
    def large_object(size):
        (work/"large.S").write_text(f".text\n.option norvc\n.global large\n.type large,@function\nlarge:\nret\n.space {size-4},0\n.size large, .-large\n")
        run(cross,"-c","-mno-relax","-march=rv32imac_zicsr_zifencei","-mabi=ilp32","large.S","-o","large.o",cwd=work)
    large_object(16252)
    out=work/"footer-max"
    run(*pack,str(out),"--page-size","16384","--prefix",prefix,"--footer")
    run(cc,"-std=gnu11","-Wall","-Wextra","-Werror","-DWILL_WCODE_MMU16_TEST",
        "-I"+str(components/"will_common/include"),"-I"+str(components/"will_wcode/include"),
        str(out/"pages.c"),str(footer_check),"-lcrypto","-o",str(out/"check"))
    run(str(out/"check"),str(out/"page-1.bin"))
    # The normal 16KiB pack accepts the same >Footer-cap payload, confirming
    # failure is specifically the Footer reserve and not the compiler.
    large_object(16256)
    run(*pack,str(work/"normal-cap"),"--page-size","16384","--prefix",prefix)
    excess=subprocess.run([*pack,str(work/"footer-excess"),"--page-size","16384","--prefix",prefix,"--footer"],capture_output=True)
    assert excess.returncode and b"Footerguard" in excess.stderr
    bad_geometry=subprocess.run([*pack,str(work/"footer-wrong-page"),"--page-size","65536","--prefix",prefix,"--footer"],capture_output=True)
    assert bad_geometry.returncode and b"Footer only supports 16KiB" in bad_geometry.stderr

    # Opt-in production Footer manifest is hash-bound across the independent
    # Python packer and C runtime canonical serialization; old --footer
    # intentionally emits no production wrapper.
    assert b"will_footer_manifest" not in (out/"pages.c").read_bytes()
    prod=work/"footer-production-graph"
    run(sys.executable,str(root/"tools/willpack/pages.py"),str(work/"spec.json"),str(prod),
        "--page-size","16384","--prefix",prefix,"--footer-production","--provider-c","1")
    prod_check=work/"footer_prod_check.c"
    prod_check.write_text(r'''#include "provider-1.h"
#include <assert.h>
#include <string.h>
int main(void) {
    assert(will_footer_manifest.manifest==&will_pages);
    assert(will_footer_manifest.format==WILL_CODE_MANIFEST_FOOTER_V3);
    assert(will_pages.count==2&&will_pages.functions==3);
    uint8_t digest[32];
    assert(will_wcode_footer_manifest_valid(&will_footer_manifest));
    assert(will_wcode_manifest_footer_digest(&will_pages,digest));
    assert(!memcmp(digest,will_footer_manifest.sha256,32));
    for(unsigned i=0;i<will_pages.count;i++) {
        const will_code_unit_t *a=&will_pages.pages[i].unit,*b=&will_pages_catalog.units[i];
        assert(!memcmp(a->build_id,b->build_id,16));
        assert(memcmp(a->sha256,b->sha256,32));
    }
    will_code_page_t pages[2];will_code_entry_t entries[3];
    will_code_manifest_t m=will_pages;m.pages=pages;m.entries=entries;
    will_code_footer_manifest_t altered=will_footer_manifest;altered.manifest=&m;
    for(unsigned i=0;i<11;i++) {
        memcpy(pages,will_pages.pages,sizeof pages);memcpy(entries,will_pages.entries,sizeof entries);
        switch(i) {
        case 0: pages[0].layout[0]^=1;break;
        case 1: pages[0].unit.sha256[0]^=1;break;
        case 2: pages[0].unit.provider=2;break;
        case 3: pages[0].unit.version++;break;
        case 4: pages[0].unit.byte_size++;break;
        case 5: pages[0].unit.logical_address+=2*WILL_CODE_SIZE;break;
        case 6: for(unsigned j=0;j<2;j++)pages[j].unit.build_id[0]^=1;break;
        case 7: entries[0].version++;break;
        case 8: entries[0].offset+=2;break;
        case 9: entries[0].id+=1234;break;
        case 10: entries[0].page_id=2;break;
        }
        assert(!will_wcode_footer_manifest_valid(&altered));
        /* If field change leaves a valid manifest, its independent
           canonical digest must differ rather than just rejecting shape. */
        if(will_wcode_manifest_footer_digest(&m,digest))
            assert(memcmp(digest,will_footer_manifest.sha256,32));
    }
    return 0;
}''')
    run(cc,"-std=gnu11","-Wall","-Wextra","-Werror","-DWILL_WCODE_MMU16_TEST",
        "-I"+str(prod), *["-I"+str(p) for p in sorted(components.glob("*/include"))],
        str(components/"will_wcode/src/pages.c"),str(components/"will_wcode/src/footer.c"),
        str(prod/"pages.c"),str(prod_check),"-lcrypto","-o",str(prod/"check"))
    run(str(prod/"check"))
    bad_prod=subprocess.run([sys.executable,str(root/"tools/willpack/pages.py"),str(work/"spec.json"),
        str(work/"footer-production-64"),"--page-size","65536","--prefix",prefix,"--footer-production"],
        capture_output=True)
    assert bad_prod.returncode and b"Footer only supports 16KiB" in bad_prod.stderr
