// make_greeting!(name) defines fn greeting() -> &'static str that names the crate. rustc loads
// this crate as a shared library while it compiles rust_demo.
use proc_macro::TokenStream;

#[proc_macro]
pub fn make_greeting(input: TokenStream) -> TokenStream {
    let name = input.to_string();
    format!("fn greeting() -> &'static str {{ \"hello from {name}, built on vOS\" }}").parse().unwrap()
}
