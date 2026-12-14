// syzdump: export syzkaller's compiled syscall descriptions as the JSON IR
// that tools/sysguard/gen_table.py turns into smash's syscall-guard table.
//
// Build inside a syzkaller checkout (it imports syzkaller's prog package):
//
//	cp -r tools/sysguard/syzdump <syzkaller>/tools/sysguard-syzdump
//	cd <syzkaller> && make descriptions
//	go run ./tools/sysguard-syzdump -os linux -arch amd64 > linux_amd64.json
//
// The IR keeps only what the guard needs: where user memory the kernel
// touches is, and how big it is. Scalars, resources, vmas and checksums are
// dropped; a type that contains no pointer becomes a "blob".
//
// Types (deduplicated, referenced by index):
//
//	{"k":"blob","size":N|-1,"str":bool}     no pointers inside; str = NUL-terminated
//	{"k":"ptr","elem":T,"opt":bool}           a user pointer (pointer-sized)
//	{"k":"struct","size":N|-1,"fields":[F]}  only fields that hold pointers
//	{"k":"array","elem":T,"esize":N|-1,"count":N|-1}
//	{"k":"union","size":N|-1,"variants":[T]}
//
// A field or argument that is a pointer carries "len", the length of the
// pointee when syzkaller ties one to it (len[...] / bytesize[...]):
//
//	{"src":"arg","i":I,"unit":U}                 syscall argument I
//	{"src":"argderef","i":I,"w":W,"unit":U}      *(uintW*)arg I   (socklen_t*)
//	{"src":"field","off":O,"w":W,"unit":U}       a field of the enclosing struct
//
// unit is bytes per count: the array element size for element counts, 1 for
// byte sizes, BitSize/8 for bytesizeN.
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"sort"

	"github.com/google/syzkaller/prog"
	_ "github.com/google/syzkaller/sys"
)

type Len struct {
	Src  string `json:"src"`
	I    int    `json:"i,omitempty"`
	Off  int64  `json:"off,omitempty"`
	W    uint64 `json:"w,omitempty"`
	Unit uint64 `json:"unit"`
}

type FieldIR struct {
	Name string `json:"name"`
	Off  int64  `json:"off"` // -1: after a variable-length field
	T    int    `json:"t"`
	Len  *Len   `json:"len,omitempty"`
}

type TypeIR struct {
	K        string    `json:"k"`
	Name     string    `json:"name,omitempty"`
	Size     int64     `json:"size"`
	Str      bool      `json:"str,omitempty"`
	Elem     int       `json:"elem,omitempty"`
	Opt      bool      `json:"opt,omitempty"`
	Fields   []FieldIR `json:"fields,omitempty"`
	Esize    int64     `json:"esize,omitempty"`
	Count    int64     `json:"count,omitempty"`
	Variants []int     `json:"variants,omitempty"`
}

type KeyIR struct {
	Arg int    `json:"arg"`
	W   uint64 `json:"w"` // argument width in bytes (compare the low W bytes)
	Val uint64 `json:"val"`
}

type ArgIR struct {
	I   int  `json:"i"`
	T   int  `json:"t"`
	Len *Len `json:"len,omitempty"`
}

// FdIR: a top-level argument that is a resource: an fd of some kind
// (syzkaller kind "fd" or a sub-kind: fd_sndseq, sock_nl_route; some fd
// kinds, like sock_nl_generic_init, are declared on int32, not fd), or a
// non-fd resource (a pid, a key serial). The guard applies a variant only
// to fds that can be of its resource's kind (gen_table.py derives the
// kind's fstat signature from the resource's constructors; a kind it cannot
// tell imposes no condition).
type FdIR struct {
	I   int    `json:"i"`
	Res string `json:"res"`
}

// StrIR: an argument pointing to a constant string (an openat path).
type StrIR struct {
	I    int      `json:"i"`
	Vals []string `json:"vals"`
}

type CallIR struct {
	Name string  `json:"name"`
	Call string  `json:"call"`
	NR   uint64  `json:"nr"`
	Keys []KeyIR `json:"keys,omitempty"`
	Args []ArgIR `json:"args"`
	Fds  []FdIR  `json:"fds,omitempty"`
	Strs []StrIR `json:"strs,omitempty"`
	Ret  string  `json:"ret,omitempty"` // the resource the call returns
}

// ResIR: a resource kind, with the calls that create exactly it or a
// sub-kind (syzkaller's precise constructors; pseudo-syscalls included).
type ResIR struct {
	Kind  []string `json:"kind"`
	Ctors []string `json:"ctors"`
}

type Out struct {
	OS      string           `json:"os"`
	Arch    string           `json:"arch"`
	PtrSize uint64           `json:"ptrsize"`
	Types   []TypeIR         `json:"types"`
	Calls   []CallIR         `json:"calls"`
	Res     map[string]ResIR `json:"resources"`
	// Pseudo-syscalls (syz_open_dev, syz_init_net_socket, ...) that construct
	// resources: their keys, strings and resource arguments (no types).
	Pseudo []CallIR `json:"pseudo"`
}

// shape: the keys, constant strings, fd arguments and returned resource of c.
func shape(c *prog.Syscall, ci *CallIR, res map[string]*prog.ResourceDesc) {
	for i, a := range c.Args {
		switch at := a.Type.(type) {
		case *prog.ResourceType:
			ci.Fds = append(ci.Fds, FdIR{I: i, Res: at.Desc.Name})
			res[at.Desc.Name] = at.Desc
		case *prog.PtrType:
			if b, ok := at.Elem.(*prog.BufferType); ok && len(b.Values) > 0 {
				ci.Strs = append(ci.Strs, StrIR{I: i, Vals: b.Values})
			}
		}
	}
	if r, ok := c.Ret.(*prog.ResourceType); ok {
		ci.Ret = r.Desc.Name
	}
}

type dumper struct {
	out    Out
	ids    map[prog.Type]int
	hasPtr map[prog.Type]int // 0 unknown, 1 no, 2 yes, 3 in progress
}

func sizeOf(t prog.Type) int64 {
	if t.Varlen() {
		return -1
	}
	return int64(t.Size())
}

// containsPtr: does a pointer occur anywhere inside t (without following it)?
func (d *dumper) containsPtr(t prog.Type) bool {
	switch d.hasPtr[t] {
	case 1:
		return false
	case 2, 3: // a cycle can only go through a pointer
		return true
	}
	d.hasPtr[t] = 3
	r := false
	switch tt := t.(type) {
	case *prog.PtrType:
		r = true
	case *prog.StructType:
		for _, f := range tt.Fields {
			if d.containsPtr(f.Type) {
				r = true
			}
		}
	case *prog.UnionType:
		for _, f := range tt.Fields {
			if d.containsPtr(f.Type) {
				r = true
			}
		}
	case *prog.ArrayType:
		r = d.containsPtr(tt.Elem)
	}
	if r {
		d.hasPtr[t] = 2
	} else {
		d.hasPtr[t] = 1
	}
	return r
}

func (d *dumper) add(ti TypeIR) int {
	d.out.Types = append(d.out.Types, ti)
	return len(d.out.Types) - 1
}

func isStr(t prog.Type) bool {
	if b, ok := t.(*prog.BufferType); ok {
		switch b.Kind {
		case prog.BufferString, prog.BufferFilename, prog.BufferGlob:
			return !b.NoZ && b.Varlen()
		}
	}
	return false
}

// unitFor: bytes per len[] count for a pointee of type t.
func unitFor(lt *prog.LenType, target prog.Type) uint64 {
	if lt.BitSize != 0 {
		return lt.BitSize / 8
	}
	if a, ok := target.(*prog.ArrayType); ok && !a.Elem.Varlen() {
		return a.Elem.Size()
	}
	return 1
}

func (d *dumper) typ(t prog.Type) int {
	if id, ok := d.ids[t]; ok {
		return id
	}
	if !d.containsPtr(t) {
		id := d.add(TypeIR{K: "blob", Name: t.Name(), Size: sizeOf(t), Str: isStr(t)})
		d.ids[t] = id
		return id
	}
	switch tt := t.(type) {
	case *prog.PtrType:
		id := d.add(TypeIR{K: "ptr", Name: t.Name(), Size: sizeOf(t), Opt: t.Optional()})
		d.ids[t] = id
		e := d.typ(tt.Elem)
		d.out.Types[id].Elem = e
		return id
	case *prog.ArrayType:
		id := d.add(TypeIR{K: "array", Name: t.Name(), Size: sizeOf(t), Esize: sizeOf(tt.Elem), Count: -1})
		d.ids[t] = id
		if tt.Kind == prog.ArrayRangeLen && tt.RangeBegin == tt.RangeEnd {
			d.out.Types[id].Count = int64(tt.RangeBegin)
		}
		e := d.typ(tt.Elem)
		d.out.Types[id].Elem = e
		return id
	case *prog.StructType:
		id := d.add(TypeIR{K: "struct", Name: t.Name(), Size: sizeOf(t)})
		d.ids[t] = id
		// Offsets: syzkaller inserts explicit padding fields, and all but the
		// last bitfield of a group have Size() == 0, so the offset is the sum
		// of the preceding fields' sizes until a variable-length one.
		offs := make([]int64, len(tt.Fields))
		var off int64
		for i, f := range tt.Fields {
			offs[i] = off
			if off >= 0 {
				if f.Type.Varlen() {
					off = -1
				} else {
					off += int64(f.Type.Size())
				}
			}
		}
		var fields []FieldIR
		for i, f := range tt.Fields {
			if !d.containsPtr(f.Type) {
				continue
			}
			fi := FieldIR{Name: f.Name, Off: offs[i], T: d.typ(f.Type)}
			if p, ok := f.Type.(*prog.PtrType); ok {
				fi.Len = siblingLen(tt.Fields, offs, f.Name, p.Elem)
			}
			fields = append(fields, fi)
		}
		d.out.Types[id].Fields = fields
		return id
	case *prog.UnionType:
		id := d.add(TypeIR{K: "union", Name: t.Name(), Size: sizeOf(t)})
		d.ids[t] = id
		var vs []int
		for _, f := range tt.Fields {
			vs = append(vs, d.typ(f.Type))
		}
		d.out.Types[id].Variants = vs
		return id
	}
	panic(fmt.Sprintf("containsPtr but unhandled type %T", t))
}

// siblingLen: a len[name] field in the same struct (fixed offset only).
func siblingLen(fields []prog.Field, offs []int64, name string, target prog.Type) *Len {
	for i, f := range fields {
		lt, ok := f.Type.(*prog.LenType)
		if !ok || len(lt.Path) != 1 || lt.Path[0] != name || lt.Offset || offs[i] < 0 || lt.IsBitfield() {
			continue
		}
		return &Len{Src: "field", Off: offs[i], W: lt.Size(), Unit: unitFor(lt, target)}
	}
	return nil
}

func argLen(args []prog.Field, name string, target prog.Type) *Len {
	for i, a := range args {
		switch at := a.Type.(type) {
		case *prog.LenType:
			if len(at.Path) == 1 && at.Path[0] == name && !at.Offset {
				return &Len{Src: "arg", I: i, W: at.Size(), Unit: unitFor(at, target)}
			}
		case *prog.PtrType:
			if lt, ok := at.Elem.(*prog.LenType); ok && len(lt.Path) == 1 && lt.Path[0] == name && !lt.Offset {
				return &Len{Src: "argderef", I: i, W: lt.Size(), Unit: unitFor(lt, target)}
			}
		}
	}
	return nil
}

func main() {
	osName := flag.String("os", "linux", "target OS")
	arch := flag.String("arch", "amd64", "target arch")
	flag.Parse()
	target, err := prog.GetTarget(*osName, *arch)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	d := &dumper{ids: map[prog.Type]int{}, hasPtr: map[prog.Type]int{}}
	d.out = Out{OS: *osName, Arch: *arch, PtrSize: target.PtrSize, Res: map[string]ResIR{}}
	used := map[string]*prog.ResourceDesc{}
	for _, c := range target.Syscalls {
		// Disabled calls are kept: syzkaller disables them for fuzzing
		// reasons, the kernel still has them.
		if len(c.CallName) > 4 && c.CallName[:4] == "syz_" {
			continue // pseudo-syscalls (executor helpers), not kernel entry points
		}
		ci := CallIR{Name: c.Name, Call: c.CallName, NR: c.NR, Args: []ArgIR{}}
		shape(c, &ci, used)
		for i, a := range c.Args {
			switch at := a.Type.(type) {
			case *prog.ConstType:
				if !at.IsPad {
					ci.Keys = append(ci.Keys, KeyIR{Arg: i, W: at.Size(), Val: at.Val})
				}
			case *prog.FlagsType:
				if len(at.Vals) == 1 && !at.BitMask {
					ci.Keys = append(ci.Keys, KeyIR{Arg: i, W: at.Size(), Val: at.Vals[0]})
				}
			}
			if !d.containsPtr(a.Type) {
				continue
			}
			ai := ArgIR{I: i, T: d.typ(a.Type)}
			if p, ok := a.Type.(*prog.PtrType); ok {
				ai.Len = argLen(c.Args, a.Name, p.Elem)
			}
			ci.Args = append(ci.Args, ai)
		}
		d.out.Calls = append(d.out.Calls, ci)
	}
	sort.SliceStable(d.out.Calls, func(i, j int) bool { return d.out.Calls[i].Name < d.out.Calls[j].Name })
	// Every resource a call takes, with its precise constructors; the
	// pseudo-syscalls among them are dumped too (keys, strings, fds).
	pseudo := map[string]*prog.Syscall{}
	for name, r := range used {
		ri := ResIR{Kind: r.Kind, Ctors: []string{}}
		for _, ct := range r.Ctors {
			if !ct.Precise {
				continue // a call returning a parent kind (any fd): not a constructor of this kind
			}
			ri.Ctors = append(ri.Ctors, ct.Call.Name)
			if len(ct.Call.CallName) > 4 && ct.Call.CallName[:4] == "syz_" {
				pseudo[ct.Call.Name] = ct.Call
			}
		}
		sort.Strings(ri.Ctors)
		d.out.Res[name] = ri
	}
	for _, c := range pseudo {
		ci := CallIR{Name: c.Name, Call: c.CallName, NR: c.NR, Args: []ArgIR{}}
		for i, a := range c.Args {
			switch at := a.Type.(type) {
			case *prog.ConstType:
				if !at.IsPad {
					ci.Keys = append(ci.Keys, KeyIR{Arg: i, W: at.Size(), Val: at.Val})
				}
			case *prog.FlagsType:
				if len(at.Vals) == 1 && !at.BitMask {
					ci.Keys = append(ci.Keys, KeyIR{Arg: i, W: at.Size(), Val: at.Vals[0]})
				}
			}
		}
		shape(c, &ci, map[string]*prog.ResourceDesc{})
		d.out.Pseudo = append(d.out.Pseudo, ci)
	}
	sort.Slice(d.out.Pseudo, func(i, j int) bool { return d.out.Pseudo[i].Name < d.out.Pseudo[j].Name })
	enc := json.NewEncoder(os.Stdout)
	if err := enc.Encode(d.out); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
