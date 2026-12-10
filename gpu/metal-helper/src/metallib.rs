//! Metallib container fix-ups applied before metal2vulkan parses a library.
//!
//! Container 2.2 and older (Mapbox's embedded library in SpeedTest's Map tab) have no
//! extended-header tag list: public metadata starts right where the function list ends.
//! metal2vulkan always reads a tag list there, walks the metadata and bitcode as tags and
//! fails with `Container(BadTag)` near the end of the file. Such a library gets an empty
//! extended header (`ENDT`) and its later sections move by those four bytes; the function
//! entries' `OFFT` offsets are section-relative and stay valid.

use std::borrow::Cow;

const HEADER_LEN: usize = 0x58;
const FILE_SIZE_AT: usize = 16;
const FUNCTION_LIST_AT: usize = 24;
/// Public metadata, private metadata and bitcode `(offset, size)` pairs.
const SECTION_AT: [usize; 3] = [40, 56, 72];
const ENDT: &[u8; 4] = b"ENDT";

fn u64_at(bytes: &[u8], at: usize) -> Option<u64> {
    Some(u64::from_le_bytes(bytes.get(at..at + 8)?.try_into().ok()?))
}

/// `bytes` with an empty extended header inserted when the function list runs straight into
/// the next section; otherwise `bytes` unchanged (including anything that is not a metallib).
pub fn with_extended_header(bytes: &[u8]) -> Cow<'_, [u8]> {
    let Some(insert) = missing_extended_header(bytes) else {
        return Cow::Borrowed(bytes);
    };
    let mut out = Vec::with_capacity(bytes.len() + ENDT.len());
    out.extend_from_slice(&bytes[..insert]);
    out.extend_from_slice(ENDT);
    out.extend_from_slice(&bytes[insert..]);
    let shift = ENDT.len() as u64;
    for at in SECTION_AT.into_iter().chain([FILE_SIZE_AT]) {
        let value = u64_at(&out, at).unwrap_or(0);
        let value = if at == FILE_SIZE_AT || value >= insert as u64 {
            value + shift
        } else {
            value
        };
        out[at..at + 8].copy_from_slice(&value.to_le_bytes());
    }
    Cow::Owned(out)
}

/// The file offset where the extended header belongs when it is absent.
fn missing_extended_header(bytes: &[u8]) -> Option<usize> {
    if bytes.len() < HEADER_LEN || &bytes[..4] != b"MTLB" {
        return None;
    }
    let file_size = u64_at(bytes, FILE_SIZE_AT)?;
    let list_end = u64_at(bytes, FUNCTION_LIST_AT)?
        .checked_add(4)?
        .checked_add(u64_at(bytes, FUNCTION_LIST_AT + 8)?)?;
    if list_end < HEADER_LEN as u64 || list_end > file_size || file_size > bytes.len() as u64 {
        return None;
    }
    let next = SECTION_AT
        .iter()
        .filter_map(|&at| u64_at(bytes, at))
        .filter(|&offset| offset >= list_end)
        .min()?;
    (next == list_end).then(|| list_end as usize)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn set_u64(bytes: &mut [u8], at: usize, value: u64) {
        bytes[at..at + 8].copy_from_slice(&value.to_le_bytes());
    }

    /// `bytes` rewritten in the container 2.2 layout: the extended-header tag list between the
    /// function list and public metadata removed, later sections moved down.
    fn without_extended_header(bytes: &[u8]) -> Vec<u8> {
        let list_end = (u64_at(bytes, FUNCTION_LIST_AT).unwrap()
            + 4
            + u64_at(bytes, FUNCTION_LIST_AT + 8).unwrap()) as usize;
        let public = u64_at(bytes, SECTION_AT[0]).unwrap() as usize;
        assert!(public > list_end, "fixture has an extended header");
        let removed = (public - list_end) as u64;
        let mut out = [&bytes[..list_end], &bytes[public..]].concat();
        for at in SECTION_AT {
            let value = u64_at(&out, at).unwrap();
            set_u64(&mut out, at, value - removed);
        }
        let size = u64_at(&out, FILE_SIZE_AT).unwrap();
        set_u64(&mut out, FILE_SIZE_AT, size - removed);
        out[6..10].copy_from_slice(&[2, 0, 2, 0]);
        out
    }

    fn fixture() -> &'static [u8] {
        include_bytes!(concat!(env!("OUT_DIR"), "/colored.metallib"))
    }

    #[test]
    fn current_layout_is_unchanged() {
        assert!(matches!(with_extended_header(fixture()), Cow::Borrowed(_)));
        for junk in [&b""[..], b"MTLB", b"MTLBbad", &[0u8; HEADER_LEN]] {
            assert!(matches!(with_extended_header(junk), Cow::Borrowed(_)));
        }
    }

    #[test]
    fn container_2_2_without_extended_header_parses() {
        use metal2vulkan::library::Library;
        let old = without_extended_header(fixture());
        let err = Library::from_metallib(&old)
            .err()
            .expect("raw 2.2 layout")
            .to_string();
        assert!(err.contains("BadTag"), "{err}");
        let fixed = with_extended_header(&old);
        assert!(matches!(fixed, Cow::Owned(_)));
        let lib = Library::from_metallib(&fixed).expect("fixed 2.2 layout");
        let reference = Library::from_metallib(fixture()).unwrap();
        let names = |l: &Library| l.functions().map(|f| f.name.to_owned()).collect::<Vec<_>>();
        assert_eq!(names(&lib), names(&reference));
        assert!(names(&lib).iter().any(|n| n == "colored_vertex"));
    }

    #[test]
    fn truncated_or_inconsistent_headers_are_left_alone() {
        let mut old = without_extended_header(fixture());
        let size = old.len() as u64;
        set_u64(&mut old, FILE_SIZE_AT, size + 1);
        assert!(matches!(with_extended_header(&old), Cow::Borrowed(_)));
        set_u64(&mut old, FILE_SIZE_AT, size);
        set_u64(&mut old, FUNCTION_LIST_AT + 8, u64::MAX);
        assert!(matches!(with_extended_header(&old), Cow::Borrowed(_)));
    }
}
