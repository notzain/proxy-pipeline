//! Thread-safe, zero-allocation-per-message `libxml2` XSD 1.0 schema validator.
//!
//! Mirrors C++ `XmlSchemaValidator`:
//! - Compiles the `xmlSchemaPtr` once during `on_configure()`.
//! - Reuses a `thread_local!` `xmlParserCtxtPtr` and `xmlSchemaValidCtxtPtr` per worker thread
//!   so validating a message performs zero context allocations and acquires zero mutexes.

use std::cell::RefCell;
use std::ffi::{c_char, c_int, c_void};
use std::sync::{Mutex, Once};

type XmlDocPtr = *mut c_void;
type XmlParserCtxtPtr = *mut c_void;
type XmlSchemaPtr = *mut c_void;
type XmlSchemaParserCtxtPtr = *mut c_void;
type XmlSchemaValidCtxtPtr = *mut c_void;

// XML_PARSE_NONET (1<<11) | XML_PARSE_NOWARNING (1<<5) | XML_PARSE_NOERROR (1<<6) | XML_PARSE_COMPACT (1<<16)
const XML_PARSE_FLAGS: c_int = (1 << 11) | (1 << 5) | (1 << 6) | (1 << 16);

extern "C" {
    fn xmlInitParser();
    fn xmlNewParserCtxt() -> XmlParserCtxtPtr;
    fn xmlFreeParserCtxt(ctxt: XmlParserCtxtPtr);
    fn xmlCtxtReset(ctxt: XmlParserCtxtPtr);
    fn xmlCtxtReadMemory(
        ctxt: XmlParserCtxtPtr,
        buffer: *const c_char,
        size: c_int,
        url: *const c_char,
        encoding: *const c_char,
        options: c_int,
    ) -> XmlDocPtr;
    fn xmlFreeDoc(cur: XmlDocPtr);

    fn xmlSchemaNewMemParserCtxt(buffer: *const c_char, size: c_int) -> XmlSchemaParserCtxtPtr;
    fn xmlSchemaParse(ctxt: XmlSchemaParserCtxtPtr) -> XmlSchemaPtr;
    fn xmlSchemaFreeParserCtxt(ctxt: XmlSchemaParserCtxtPtr);
    fn xmlSchemaFree(schema: XmlSchemaPtr);

    fn xmlSchemaNewValidCtxt(schema: XmlSchemaPtr) -> XmlSchemaValidCtxtPtr;
    fn xmlSchemaFreeValidCtxt(ctxt: XmlSchemaValidCtxtPtr);
    fn xmlSchemaSetValidErrors(
        ctxt: XmlSchemaValidCtxtPtr,
        err: Option<unsafe extern "C" fn(*mut c_void, *const c_char, ...)>,
        warn: Option<unsafe extern "C" fn(*mut c_void, *const c_char, ...)>,
        ctx: *mut c_void,
    );
    fn xmlSchemaValidateDoc(ctxt: XmlSchemaValidCtxtPtr, instance: XmlDocPtr) -> c_int;
}

unsafe extern "C" fn silent_cb(_ctx: *mut c_void, _msg: *const c_char, _: ...) {}

struct ThreadContexts {
    parser_ctxt: XmlParserCtxtPtr,
    valid_ctxt: XmlSchemaValidCtxtPtr,
    cached_schema: XmlSchemaPtr,
}

impl Drop for ThreadContexts {
    fn drop(&mut self) {
        unsafe {
            if !self.valid_ctxt.is_null() {
                xmlSchemaFreeValidCtxt(self.valid_ctxt);
            }
            if !self.parser_ctxt.is_null() {
                xmlFreeParserCtxt(self.parser_ctxt);
            }
        }
    }
}

thread_local! {
    static TL_CTX: RefCell<ThreadContexts> = RefCell::new(ThreadContexts {
        parser_ctxt: unsafe { xmlNewParserCtxt() },
        valid_ctxt: std::ptr::null_mut(),
        cached_schema: std::ptr::null_mut(),
    });
}

pub struct CompiledSchema {
    schema: XmlSchemaPtr,
}

// Safety: `xmlSchemaPtr` is read-only after `xmlSchemaParse`; each worker thread
// creates and owns its own `xmlParserCtxtPtr` and `xmlSchemaValidCtxtPtr`.
unsafe impl Send for CompiledSchema {}
unsafe impl Sync for CompiledSchema {}

impl Drop for CompiledSchema {
    fn drop(&mut self) {
        if !self.schema.is_null() {
            unsafe { xmlSchemaFree(self.schema) };
        }
    }
}

impl CompiledSchema {
    pub fn parse(xsd_content: &[u8]) -> Result<Self, String> {
        static INIT: Once = Once::new();
        static PARSE_LOCK: Mutex<()> = Mutex::new(());
        INIT.call_once(|| unsafe { xmlInitParser() });

        if xsd_content.is_empty() {
            return Err("Cannot parse empty schema content".to_string());
        }

        let _guard = PARSE_LOCK.lock().unwrap();
        let schema = unsafe {
            let parser = xmlSchemaNewMemParserCtxt(
                xsd_content.as_ptr() as *const c_char,
                xsd_content.len() as c_int,
            );
            if parser.is_null() {
                return Err("Failed to create XSD parser context".to_string());
            }
            let s = xmlSchemaParse(parser);
            xmlSchemaFreeParserCtxt(parser);
            s
        };

        if schema.is_null() {
            return Err("Failed to parse XSD schema".to_string());
        }
        Ok(Self { schema })
    }

    pub fn validate(&self, xml_bytes: &[u8]) -> Result<(), &'static str> {
        if xml_bytes.is_empty() {
            return Err("Empty XML payload");
        }

        TL_CTX.with(|cell| {
            let mut tl = cell.borrow_mut();
            if tl.parser_ctxt.is_null() {
                return Err("Failed to create XML parser context");
            }
            unsafe {
                if tl.cached_schema != self.schema || tl.valid_ctxt.is_null() {
                    if !tl.valid_ctxt.is_null() {
                        xmlSchemaFreeValidCtxt(tl.valid_ctxt);
                    }
                    tl.valid_ctxt = xmlSchemaNewValidCtxt(self.schema);
                    tl.cached_schema = self.schema;
                    if !tl.valid_ctxt.is_null() {
                        xmlSchemaSetValidErrors(
                            tl.valid_ctxt,
                            Some(silent_cb),
                            Some(silent_cb),
                            std::ptr::null_mut(),
                        );
                    }
                }
                if tl.parser_ctxt.is_null() {
                    tl.parser_ctxt = xmlNewParserCtxt();
                }
                if tl.parser_ctxt.is_null() || tl.valid_ctxt.is_null() {
                    return Err("libxml2 context init failure");
                }
                xmlCtxtReset(tl.parser_ctxt);
                let doc = xmlCtxtReadMemory(
                    tl.parser_ctxt,
                    xml_bytes.as_ptr() as *const c_char,
                    xml_bytes.len() as c_int,
                    b"noname.xml\0".as_ptr() as *const c_char,
                    std::ptr::null(),
                    XML_PARSE_FLAGS,
                );
                if doc.is_null() {
                    return Err("XML parse error");
                }
                let rc = xmlSchemaValidateDoc(tl.valid_ctxt, doc);
                xmlFreeDoc(doc);
                if rc == 0 {
                    Ok(())
                } else {
                    Err("XSD schema validation failure")
                }
            }
        })
    }
}
