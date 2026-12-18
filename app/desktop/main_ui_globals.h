// SPDX-License-Identifier: GPL-3.0-only
#ifndef NUDGLET_APP_DESKTOP_MAIN_UI_GLOBALS_H
#define NUDGLET_APP_DESKTOP_MAIN_UI_GLOBALS_H

#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Text_Display.H>

extern Fl_Double_Window* main_window;
extern Fl_Box* brand_box;
extern Fl_Box* intro_box;
extern Fl_Button* command_palette_button;
extern Fl_Input* search_input;
extern Fl_Choice* category_choice;
extern Fl_Browser* capability_browser;
extern Fl_Tabs* workspace_tabs;
extern Fl_Box* detail_category;
extern Fl_Box* detail_title;
extern Fl_Box* detail_description;
extern Fl_Box* detail_state;
extern Fl_Box* detail_inputs;
extern Fl_Box* detail_outputs;
extern Fl_Box* detail_permissions;
extern Fl_Box* detail_resize_spacer;
extern Fl_Button* copy_id_button;
extern Fl_Button* code_reader_choose_button;
extern Fl_Button* code_reader_clear_button;
extern Fl_Button* code_reader_screen_capture_button;
extern Fl_Box* code_reader_selection_count;
extern Fl_Input* code_reader_selection_display;
extern Fl_Check_Button* code_reader_include_payload;
extern Fl_Button* code_reader_scan_button;
extern Fl_Button* code_reader_cancel_button;
extern Fl_Box* code_reader_status;
extern Fl_Button* code_reader_copy_button;
extern Fl_Button* code_reader_export_button;
extern Fl_Check_Button* code_reader_include_export_payload;
extern Fl_Text_Display* code_reader_result_display;
extern Fl_Box* code_builder_intro;
extern Fl_Choice* code_builder_payload_type;
extern Fl_Choice* code_builder_correction;
extern Fl_Choice* code_builder_symbology;
extern Fl_Scroll* code_builder_form_scroll;
extern Fl_Group* code_builder_text_group;
extern Fl_Input* code_builder_text_value;
extern Fl_Box* code_builder_text_help;
extern Fl_Group* code_builder_url_group;
extern Fl_Input* code_builder_url_value;
extern Fl_Box* code_builder_url_help;
extern Fl_Group* code_builder_contact_group;
extern Fl_Input* code_builder_contact_formatted_name;
extern Fl_Input* code_builder_contact_organization;
extern Fl_Input* code_builder_contact_family_name;
extern Fl_Input* code_builder_contact_given_name;
extern Fl_Input* code_builder_contact_additional_name;
extern Fl_Input* code_builder_contact_prefix;
extern Fl_Input* code_builder_contact_suffix;
extern Fl_Input* code_builder_contact_url;
extern Fl_Input* code_builder_contact_phones;
extern Fl_Input* code_builder_contact_emails;
extern Fl_Group* code_builder_wifi_group;
extern Fl_Input* code_builder_wifi_ssid;
extern Fl_Input* code_builder_wifi_password;
extern Fl_Choice* code_builder_wifi_authentication;
extern Fl_Check_Button* code_builder_wifi_hidden;
extern Fl_Group* code_builder_event_group;
extern Fl_Input* code_builder_event_timestamp;
extern Fl_Input* code_builder_event_uid;
extern Fl_Input* code_builder_event_start;
extern Fl_Input* code_builder_event_end;
extern Fl_Input* code_builder_event_summary;
extern Fl_Input* code_builder_event_location;
extern Fl_Input* code_builder_event_description;
extern Fl_Group* code_builder_product_group;
extern Fl_Input* code_builder_product_identifier;
extern Fl_Box* code_builder_product_help;
extern Fl_Input* code_builder_sheet_preview;
extern Fl_Button* code_builder_add_to_sheet_button;
extern Fl_Button* code_builder_clear_sheet_button;
extern Fl_Box* code_builder_sheet_count;
extern Fl_Choice* code_builder_sheet_columns;
extern Fl_Choice* code_builder_sheet_rows;
extern Fl_Button* code_builder_single_button;
extern Fl_Button* code_builder_sheet_button;
extern Fl_Button* code_builder_cancel_button;
extern Fl_Box* code_builder_privacy_note;
extern Fl_Box* code_builder_status;
extern Fl_Text_Display* code_builder_result_display;
extern Fl_Text_Display* code_builder_stderr_display;
extern Fl_Input* command_arguments_input;
extern Fl_Button* run_command_button;
extern Fl_Button* cancel_command_button;
extern Fl_Text_Display* command_result_display;
extern Fl_Box* status_box;

#endif
