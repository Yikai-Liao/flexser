// SPDX-License-Identifier: MIT

//! Pull-side narrow waist (`ValueCursor<'c>`) and zero-per-container-allocation [`DocCursor<'c>`]
//! supporting `WalkOrder::{Source, LexBytes, ScalarsBeforeTables}` and centralized
//! `NodeKind::Element -> Object` cross-format lowering.

use crate::core::model::WalkOrder;
use crate::core::model::tape::{Document, Node, NodeKind};

/// Lazy `O(1)`-empty, on-demand-counted child span attached to `BeginMap` and `BeginSeq` events.
#[derive(Clone, Copy, Debug)]
pub enum ChildSpan<'c> {
    /// Precomputed exact child count (empty containers, projected elements, or pre-sorted maps).
    Fixed(usize),
    /// Direct tape range `[cur..end)` whose length is counted via `val_or_end` skips only if requested.
    Range {
        /// Backing document reference (covariant from `&'c Document<'a>`).
        doc: &'c Document<'c>,
        /// First direct child index.
        cur: u32,
        /// Exclusive subtree end index.
        end: u32,
    },
}

impl<'c> ChildSpan<'c> {
    /// Returns `true` in `O(1)` when the container has zero children.
    #[inline]
    #[must_use]
    pub const fn is_empty(self) -> bool {
        match self {
            Self::Fixed(n) => n == 0,
            Self::Range { cur, end, .. } => cur >= end,
        }
    }

    /// Computes exact direct child count (`O(1)` when `Fixed`, `O(children)` via `val_or_end` jumps when `Range`).
    #[inline]
    #[must_use]
    pub fn count(self) -> usize {
        match self {
            Self::Fixed(n) => n,
            Self::Range { doc, mut cur, end } => {
                let nodes = doc.nodes();
                let mut n = 0_usize;
                while cur < end {
                    let tn = nodes[cur as usize];
                    cur = if tn.is_container() {
                        tn.val_or_end()
                    } else {
                        cur + 1
                    };
                    n += 1;
                }
                n
            }
        }
    }
}

/// Pull serialization event yielded by [`ValueCursor::next_event`].
#[derive(Clone, Copy, Debug)]
pub enum WalkEvent<'c> {
    /// Start of a map/object container.
    BeginMap {
        /// `true` when the map has zero entries.
        empty: bool,
        /// Lazy child-count descriptor for counted binary formats (e.g. MessagePack).
        children: ChildSpan<'c>,
    },
    /// Key header preceding the `index`-th map entry's value events.
    MapKey {
        /// Entry key UTF-8 slice (`""` when `raw_key` contains non-UTF-8 binary bytes).
        key: &'c str,
        /// Lossless raw entry key bytes (preserves non-UTF-8 binary dictionary keys).
        raw_key: &'c [u8],
        /// Zero-based entry index within the enclosing map.
        index: usize,
    },
    /// End of a map/object container.
    EndMap {
        /// `true` when the closed map had zero entries.
        empty: bool,
    },
    /// Start of a sequence/array container.
    BeginSeq {
        /// `true` when the sequence has zero items.
        empty: bool,
        /// Lazy child-count descriptor for counted binary formats.
        children: ChildSpan<'c>,
    },
    /// Item header preceding the `index`-th sequence element's value events.
    SeqItem {
        /// Zero-based item index within the enclosing sequence.
        index: usize,
    },
    /// End of a sequence/array container.
    EndSeq {
        /// `true` when the closed sequence had zero items.
        empty: bool,
    },
    /// Start of an unprojected markup element (`project_elements == false`).
    BeginElem {
        /// Element node handle providing tag name and `attributes()`.
        node: Node<'c, 'c>,
        /// `true` when the element has zero child nodes.
        empty: bool,
    },
    /// End of an unprojected markup element (`project_elements == false`).
    EndElem {
        /// Closing element tag name.
        tag: &'c str,
    },
    /// Leaf scalar node (`Null`, `Bool`, `Int`, `Float`, `String`, `Bytes`, temporal, or markup leaf).
    Scalar(Node<'c, 'c>),
}

/// Object-safe (`&mut dyn ValueCursor<'c>`) pull narrow waist driving all wire serializers.
pub trait ValueCursor<'c> {
    /// Active map key walk order.
    fn walk_order(&self) -> WalkOrder;
    /// Yields the next preorder serialization event, or `None` once the subtree is complete.
    fn next_event(&mut self) -> Option<WalkEvent<'c>>;
}

#[derive(Clone, Copy)]
enum Frame<'c> {
    EmitNode(u32),
    SourceMap {
        cur: u32,
        end: u32,
        index: usize,
    },
    OrderedMap {
        base: usize,
        pos: usize,
        limit: usize,
    },
    Seq {
        cur: u32,
        end: u32,
        index: usize,
    },
    ProjectElemKey {
        tag: &'c str,
    },
    ProjectElemBeginSeq {
        cur: u32,
        end: u32,
    },
    CloseMap {
        empty: bool,
    },
    CloseSeq {
        empty: bool,
    },
    ElemChildren {
        tag: &'c str,
        cur: u32,
        end: u32,
    },
}

/// Iterative zero-recursion [`ValueCursor`] over any [`Node`] subtree, reusing a single depth-bounded
/// frame stack (`0` per-container `Vec` allocations on `WalkOrder::Source`).
pub struct DocCursor<'c> {
    doc: &'c Document<'c>,
    map_order: WalkOrder,
    project_elements: bool,
    pending_root: Option<u32>,
    frames: Vec<Frame<'c>>,
    order_scratch: Vec<u32>,
}

impl<'c> DocCursor<'c> {
    /// Creates a cursor rooted at `node` (covariant from any `Node<'c, 'a>` where `'a: 'c`).
    #[inline]
    #[must_use]
    pub fn new<'a: 'c>(node: Node<'c, 'a>, map_order: WalkOrder, project_elements: bool) -> Self {
        let doc: &'c Document<'c> = node.document();
        Self {
            doc,
            map_order,
            project_elements,
            pending_root: Some(node.index()),
            frames: Vec::new(),
            order_scratch: Vec::new(),
        }
    }

    /// Resets this cursor onto a new `node` while retaining `frames` and `order_scratch` capacities
    /// (`0` steady-state allocations across NDJSON / `TapeSlab` record streams).
    #[inline]
    pub fn reset<'a: 'c>(
        &mut self,
        node: Node<'c, 'a>,
        map_order: WalkOrder,
        project_elements: bool,
    ) {
        self.doc = node.document();
        self.map_order = map_order;
        self.project_elements = project_elements;
        self.pending_root = Some(node.index());
        self.frames.clear();
        self.order_scratch.clear();
    }

    #[inline]
    fn ensure_frames_cap(&mut self) {
        if self.frames.capacity() == 0 {
            self.frames.reserve(16);
        }
    }

    fn enter_node(&mut self, idx: u32) -> WalkEvent<'c> {
        let node = self.doc.node_at(idx);
        let raw = self.doc.nodes()[idx as usize];
        match raw.kind() {
            NodeKind::Object => {
                let cur = idx + 1;
                let end = raw.val_or_end();
                let empty = cur >= end;
                self.ensure_frames_cap();
                if empty {
                    self.frames.push(Frame::CloseMap { empty: true });
                    WalkEvent::BeginMap {
                        empty: true,
                        children: ChildSpan::Fixed(0),
                    }
                } else if self.map_order == WalkOrder::Source {
                    self.frames.push(Frame::SourceMap { cur, end, index: 0 });
                    WalkEvent::BeginMap {
                        empty: false,
                        children: ChildSpan::Range {
                            doc: self.doc,
                            cur,
                            end,
                        },
                    }
                } else {
                    let base = self.order_scratch.len();
                    let nodes = self.doc.nodes();
                    let mut c = cur;
                    while c < end {
                        self.order_scratch.push(c);
                        let tn = nodes[c as usize];
                        c = if tn.is_container() {
                            tn.val_or_end()
                        } else {
                            c + 1
                        };
                    }
                    let doc = self.doc;
                    match self.map_order {
                        WalkOrder::LexBytes => {
                            self.order_scratch[base..]
                                .sort_by(|&a, &b| doc.key_bytes(a).cmp(doc.key_bytes(b)));
                            let mut write = base;
                            for read in base..self.order_scratch.len() {
                                let idx_r = self.order_scratch[read];
                                if write > base
                                    && doc.key_bytes(self.order_scratch[write - 1])
                                        == doc.key_bytes(idx_r)
                                {
                                    self.order_scratch[write - 1] = idx_r;
                                } else {
                                    self.order_scratch[write] = idx_r;
                                    write += 1;
                                }
                            }
                            self.order_scratch.truncate(write);
                        }
                        WalkOrder::ScalarsBeforeTables => {
                            self.order_scratch[base..]
                                .sort_by_key(|&i| doc.nodes()[i as usize].is_container());
                        }
                        WalkOrder::Source => {}
                    }
                    let limit = self.order_scratch.len();
                    self.frames.push(Frame::OrderedMap {
                        base,
                        pos: base,
                        limit,
                    });
                    WalkEvent::BeginMap {
                        empty: false,
                        children: ChildSpan::Fixed(limit - base),
                    }
                }
            }
            NodeKind::Array => {
                let cur = idx + 1;
                let end = raw.val_or_end();
                let empty = cur >= end;
                self.ensure_frames_cap();
                if empty {
                    self.frames.push(Frame::CloseSeq { empty: true });
                    WalkEvent::BeginSeq {
                        empty: true,
                        children: ChildSpan::Fixed(0),
                    }
                } else {
                    self.frames.push(Frame::Seq { cur, end, index: 0 });
                    WalkEvent::BeginSeq {
                        empty: false,
                        children: ChildSpan::Range {
                            doc: self.doc,
                            cur,
                            end,
                        },
                    }
                }
            }
            NodeKind::Element => {
                let cur = idx + 1;
                let end = raw.val_or_end();
                let tag = node.name();
                self.ensure_frames_cap();
                if self.project_elements {
                    self.frames.push(Frame::CloseMap { empty: false });
                    self.frames.push(Frame::ProjectElemBeginSeq { cur, end });
                    self.frames.push(Frame::ProjectElemKey { tag });
                    WalkEvent::BeginMap {
                        empty: false,
                        children: ChildSpan::Fixed(1),
                    }
                } else {
                    self.frames.push(Frame::ElemChildren { tag, cur, end });
                    WalkEvent::BeginElem {
                        node,
                        empty: cur >= end,
                    }
                }
            }
            _ => WalkEvent::Scalar(node),
        }
    }
}

impl<'c> ValueCursor<'c> for DocCursor<'c> {
    #[inline]
    fn walk_order(&self) -> WalkOrder {
        self.map_order
    }

    fn next_event(&mut self) -> Option<WalkEvent<'c>> {
        if let Some(root_idx) = self.pending_root.take() {
            return Some(self.enter_node(root_idx));
        }
        let top = *self.frames.last()?;
        match top {
            Frame::EmitNode(idx) => {
                self.frames.pop();
                Some(self.enter_node(idx))
            }
            Frame::SourceMap {
                mut cur,
                end,
                index,
            } => {
                if cur >= end {
                    self.frames.pop();
                    return Some(WalkEvent::EndMap { empty: false });
                }
                let idx = cur;
                let tn = self.doc.nodes()[idx as usize];
                cur = if tn.is_container() {
                    tn.val_or_end()
                } else {
                    idx + 1
                };
                if let Some(Frame::SourceMap {
                    cur: slot_cur,
                    index: slot_idx,
                    ..
                }) = self.frames.last_mut()
                {
                    *slot_cur = cur;
                    *slot_idx = index + 1;
                }
                let key = self.doc.node_at(idx).key();
                let raw_key = self.doc.key_bytes(idx);
                self.frames.push(Frame::EmitNode(idx));
                Some(WalkEvent::MapKey {
                    key,
                    raw_key,
                    index,
                })
            }
            Frame::OrderedMap { base, pos, limit } => {
                if pos >= limit {
                    self.frames.pop();
                    self.order_scratch.truncate(base);
                    return Some(WalkEvent::EndMap { empty: false });
                }
                let idx = self.order_scratch[pos];
                if let Some(Frame::OrderedMap { pos: slot_pos, .. }) = self.frames.last_mut() {
                    *slot_pos = pos + 1;
                }
                let key = self.doc.node_at(idx).key();
                let raw_key = self.doc.key_bytes(idx);
                self.frames.push(Frame::EmitNode(idx));
                Some(WalkEvent::MapKey {
                    key,
                    raw_key,
                    index: pos - base,
                })
            }
            Frame::Seq {
                mut cur,
                end,
                index,
            } => {
                if cur >= end {
                    self.frames.pop();
                    return Some(WalkEvent::EndSeq { empty: false });
                }
                let idx = cur;
                let tn = self.doc.nodes()[idx as usize];
                cur = if tn.is_container() {
                    tn.val_or_end()
                } else {
                    idx + 1
                };
                if let Some(Frame::Seq {
                    cur: slot_cur,
                    index: slot_idx,
                    ..
                }) = self.frames.last_mut()
                {
                    *slot_cur = cur;
                    *slot_idx = index + 1;
                }
                self.frames.push(Frame::EmitNode(idx));
                Some(WalkEvent::SeqItem { index })
            }
            Frame::ProjectElemKey { tag } => {
                self.frames.pop();
                Some(WalkEvent::MapKey {
                    key: tag,
                    raw_key: tag.as_bytes(),
                    index: 0,
                })
            }
            Frame::ProjectElemBeginSeq { cur, end } => {
                self.frames.pop();
                let empty = cur >= end;
                let children = if empty {
                    self.frames.push(Frame::CloseSeq { empty: true });
                    ChildSpan::Fixed(0)
                } else {
                    self.frames.push(Frame::Seq { cur, end, index: 0 });
                    ChildSpan::Range {
                        doc: self.doc,
                        cur,
                        end,
                    }
                };
                Some(WalkEvent::BeginSeq { empty, children })
            }
            Frame::CloseMap { empty } => {
                self.frames.pop();
                Some(WalkEvent::EndMap { empty })
            }
            Frame::CloseSeq { empty } => {
                self.frames.pop();
                Some(WalkEvent::EndSeq { empty })
            }
            Frame::ElemChildren { tag, mut cur, end } => {
                if cur >= end {
                    self.frames.pop();
                    return Some(WalkEvent::EndElem { tag });
                }
                let idx = cur;
                let tn = self.doc.nodes()[idx as usize];
                cur = if tn.is_container() {
                    tn.val_or_end()
                } else {
                    idx + 1
                };
                if let Some(Frame::ElemChildren { cur: slot_cur, .. }) = self.frames.last_mut() {
                    *slot_cur = cur;
                }
                Some(self.enter_node(idx))
            }
        }
    }
}
